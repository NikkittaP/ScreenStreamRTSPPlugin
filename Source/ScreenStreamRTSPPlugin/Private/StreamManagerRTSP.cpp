// Copyright (c) 2026 Nikita Petrov (https://github.com/NikkittaP)
// SPDX-License-Identifier: MIT

#include "StreamManagerRTSP.h"
#include "RTSPStreamerImpl.h"
#include "WhipStreamerImpl.h"

DEFINE_LOG_CATEGORY(LogStreamRTSP);

#include "Runtime/Engine/Classes/Engine/Engine.h"
#include "Engine/SceneCapture2D.h"
#include "Engine/GameViewportClient.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Engine/TextureRenderTarget2D.h"
#include "TextureResource.h"
#include "ShowFlags.h"

#include "RHICommandList.h"
#include "RenderingThread.h"
#include "Async/ParallelFor.h"

#if WITH_EDITOR
#include "UObject/UnrealType.h"   // FPropertyChangedEvent / GET_MEMBER_NAME_CHECKED
#endif

#include <atomic>

// Refcounted owner of one finished BGRA frame. The pixel array is MOVED in and
// wrapped zero-copy into one GstBuffer per pipeline (RTSP / WHIP); each pipeline
// releases its reference from its own streaming thread when the buffer is freed.
struct FSharedFrameOwner
{
	TArray<FColor>     Pixels;
	std::atomic<int32> RefCount;

	FSharedFrameOwner(TArray<FColor>&& InPixels, int32 InRefs)
		: Pixels(MoveTemp(InPixels)), RefCount(InRefs) {}

	static void Release(void* Opaque)
	{
		FSharedFrameOwner* Owner = static_cast<FSharedFrameOwner*>(Opaque);
		if (Owner->RefCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
		{
			delete Owner;
		}
	}
};

#include "Slate/WidgetRenderer.h"
#include "Blueprint/UserWidget.h"
#include "Widgets/SOverlay.h"

// Bridge FRTSPStreamerImpl logs (a UE-header-free TU) into the UE log category.
static void RtspLogToUE(int Level, const char* Msg)
{
	const FString S = UTF8_TO_TCHAR(Msg);
	switch (Level)
	{
		case 2:  UE_LOG(LogStreamRTSP, Error,   TEXT("%s"), *S); break;
		case 1:  UE_LOG(LogStreamRTSP, Warning, TEXT("%s"), *S); break;
		case 3:  UE_LOG(LogStreamRTSP, Verbose, TEXT("%s"), *S); break;
		default: UE_LOG(LogStreamRTSP, Log,     TEXT("%s"), *S); break;
	}
}

// Same bridge for the WHIP streamer TU, tagged so the two are distinguishable.
static void WhipLogToUE(int Level, const char* Msg)
{
	const FString S = UTF8_TO_TCHAR(Msg);
	switch (Level)
	{
		case 2:  UE_LOG(LogStreamRTSP, Error,   TEXT("[WHIP] %s"), *S); break;
		case 1:  UE_LOG(LogStreamRTSP, Warning, TEXT("[WHIP] %s"), *S); break;
		case 3:  UE_LOG(LogStreamRTSP, Verbose, TEXT("[WHIP] %s"), *S); break;
		default: UE_LOG(LogStreamRTSP, Log,     TEXT("[WHIP] %s"), *S); break;
	}
}

AStreamManagerRTSP::AStreamManagerRTSP()
{
	PrimaryActorTick.bCanEverTick = true;
}

// ── Transport mode ───────────────────────────────────────────────────────────
// StreamMode is the editor-facing selector; bEnableRtsp / bEnableWebRtc are what
// BeginPlay actually reads. Keeping the flags authoritative at runtime is what
// makes this addition non-breaking: code that predates the enum and writes the
// flags directly behaves exactly as before.

void AStreamManagerRTSP::ApplyStreamModeToFlags()
{
	switch (StreamMode)
	{
		case EScreenStreamMode::RtspOnly:
			bEnableRtsp = true;  bEnableWebRtc = false; break;
		case EScreenStreamMode::WebRtcOnly:
			bEnableRtsp = false; bEnableWebRtc = true;  break;
		case EScreenStreamMode::RtspAndWebRtc:
			bEnableRtsp = true;  bEnableWebRtc = true;  break;
		case EScreenStreamMode::Disabled:
			bEnableRtsp = false; bEnableWebRtc = false; break;
	}
}

void AStreamManagerRTSP::SyncStreamModeFromFlags()
{
	if (bEnableRtsp && bEnableWebRtc)       { StreamMode = EScreenStreamMode::RtspAndWebRtc; }
	else if (bEnableRtsp)                   { StreamMode = EScreenStreamMode::RtspOnly; }
	else if (bEnableWebRtc)                 { StreamMode = EScreenStreamMode::WebRtcOnly; }
	else                                    { StreamMode = EScreenStreamMode::Disabled; }
}

void AStreamManagerRTSP::SetStreamMode(EScreenStreamMode NewMode)
{
	StreamMode = NewMode;
	ApplyStreamModeToFlags();
}

EScreenStreamMode AStreamManagerRTSP::GetStreamMode() const
{
	// Derived from the flags, not from StreamMode: direct flag writes stay honest.
	if (bEnableRtsp && bEnableWebRtc) { return EScreenStreamMode::RtspAndWebRtc; }
	if (bEnableRtsp)                  { return EScreenStreamMode::RtspOnly; }
	if (bEnableWebRtc)                { return EScreenStreamMode::WebRtcOnly; }
	return EScreenStreamMode::Disabled;
}

FString AStreamManagerRTSP::GetRtspUrl(const FString& Host) const
{
	if (!bEnableRtsp)
	{
		return FString();
	}
	// Mirror the server's own fallback (see RTSPStreamerImpl::Start) so the URL we
	// report is the one clients must actually use.
	FString Path = MountPoint;
	if (Path.IsEmpty())
	{
		Path = TEXT("/cam0");
	}
	else if (!Path.StartsWith(TEXT("/")))
	{
		Path = TEXT("/") + Path;
	}
	return FString::Printf(TEXT("rtsp://%s:%d%s"), *Host, ServerPort, *Path);
}

bool AStreamManagerRTSP::IsWebRtcPublishing() const
{
	return WhipStreamerImpl != nullptr && WhipStreamerImpl->IsRunning();
}

void AStreamManagerRTSP::PostInitProperties()
{
	Super::PostInitProperties();
	// Fresh instance: make the dropdown agree with the (default) flags.
	SyncStreamModeFromFlags();
}

void AStreamManagerRTSP::PostLoad()
{
	Super::PostLoad();
	// Actors saved before StreamMode existed only carry the flags — derive the
	// mode from them so the Details panel shows what will actually happen.
	SyncStreamModeFromFlags();
}

#if WITH_EDITOR
void AStreamManagerRTSP::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (PropertyChangedEvent.GetPropertyName() ==
		GET_MEMBER_NAME_CHECKED(AStreamManagerRTSP, StreamMode))
	{
		ApplyStreamModeToFlags();
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}
#endif

void AStreamManagerRTSP::BeginPlay()
{
	Super::BeginPlay();

	// The flags are authoritative from here on; make StreamMode agree with them so
	// the PIE Details panel (and GetStreamMode()) never contradict what runs.
	SyncStreamModeFromFlags();

	if (!CaptureComponent)
	{
		UE_LOG(LogStreamRTSP, Error,
			TEXT("No CaptureComponent set! Assign a Scene Capture 2D in Stream|Source — no stream will start."));
		return;
	}

	// Report the effective transport up front: the flags are what BeginPlay acts
	// on, and they may have been set directly rather than through StreamMode.
	{
		const TCHAR* ModeText =
			(bEnableRtsp && bEnableWebRtc) ? TEXT("RTSP + WebRTC (WHIP)") :
			bEnableRtsp                    ? TEXT("RTSP only") :
			bEnableWebRtc                  ? TEXT("WebRTC (WHIP) only") :
			                                 TEXT("Disabled (no transport)");
		UE_LOG(LogStreamRTSP, Log, TEXT("Stream mode: %s — %dx%d @ %d fps"),
			ModeText, FrameWidth, FrameHeight, TargetFPS);
		if (!bEnableRtsp && !bEnableWebRtc)
		{
			UE_LOG(LogStreamRTSP, Warning,
				TEXT("Both transports are off (Stream Mode = Disabled); nothing will be published."));
		}
	}

	SetupCaptureComponent();

	// The embedded RTSP server binds ServerPort. When disabled (WHIP-only rigs)
	// we skip it entirely so several managers can coexist in one process without
	// fighting over the port; the WHIP publish below is independent of RTSP.
	if (bEnableRtsp)
	{
		FRTSPStreamerImpl::SetLogCallback(&RtspLogToUE);
		StreamerImpl = new FRTSPStreamerImpl();

		FRTSPStreamerImpl::FSettings Settings;
		Settings.Port               = ServerPort;
		Settings.MountPoint         = TCHAR_TO_UTF8(*MountPoint);
		Settings.Width              = FrameWidth;
		Settings.Height             = FrameHeight;
		Settings.Fps                = TargetFPS;
		Settings.BitrateKbps        = TargetBitrateKbps;
		Settings.bUseHardwareEncoder = bUseHardwareEncoder;

		if (!StreamerImpl->Start(Settings))
		{
			UE_LOG(LogStreamRTSP, Error, TEXT("FRTSPStreamerImpl::Start failed; RTSP stream unavailable."));
			delete StreamerImpl;
			StreamerImpl = nullptr;
		}
		else
		{
			UE_LOG(LogStreamRTSP, Log, TEXT("RTSP server listening on %s"), *GetRtspUrl());
		}
	}
	else
	{
		UE_LOG(LogStreamRTSP, Log, TEXT("RTSP server disabled; no TCP port is bound by this actor."));
	}

	// ── WebRTC/WHIP publish (independent of RTSP and of RTSP clients) ─────────
	if (bEnableWebRtc && !WhipUrl.IsEmpty())
	{
		if (!StartWhipPublisher())
		{
			UE_LOG(LogStreamRTSP, Error,
				TEXT("FWhipStreamerImpl::Start failed; WebRTC publish unavailable%s. Will retry."),
				bEnableRtsp ? TEXT(" (RTSP is unaffected)") : TEXT(""));
		}
	}
	else if (bEnableWebRtc)
	{
		UE_LOG(LogStreamRTSP, Warning,
			TEXT("WebRTC is enabled but WHIP URL is empty; set Stream|WebRTC → WHIP URL. Publish skipped."));
	}
}

bool AStreamManagerRTSP::StartWhipPublisher()
{
	if (WhipStreamerImpl)
	{
		WhipStreamerImpl->Stop();
		delete WhipStreamerImpl;
		WhipStreamerImpl = nullptr;
	}

	FWhipStreamerImpl::SetLogCallback(&WhipLogToUE);
	WhipStreamerImpl = new FWhipStreamerImpl();

	FWhipStreamerImpl::FSettings WhipSettings;
	WhipSettings.WhipEndpoint     = TCHAR_TO_UTF8(*WhipUrl);
	WhipSettings.AuthToken        = TCHAR_TO_UTF8(*WhipAuthToken);
	WhipSettings.Width            = FrameWidth;
	WhipSettings.Height           = FrameHeight;
	WhipSettings.Fps              = TargetFPS;
	WhipSettings.MinBitrateKbps   = WebRtcMinBitrateKbps;
	WhipSettings.StartBitrateKbps = WebRtcStartBitrateKbps;
	WhipSettings.MaxBitrateKbps   = WebRtcMaxBitrateKbps;
	WhipSettings.VideoCaps        = TCHAR_TO_UTF8(*WebRtcVideoCaps);
	WhipSettings.StunServer       = TCHAR_TO_UTF8(*WebRtcStunServer);

	if (!WhipStreamerImpl->Start(WhipSettings))
	{
		delete WhipStreamerImpl;
		WhipStreamerImpl = nullptr;
		return false;
	}

	// Fresh publish is up — disarm the pending retry. WhipNextBackoff is kept:
	// it is cleared only once this session stays connected (see Tick), so a
	// publish that dies right after starting keeps backing off.
	WhipRetryDelay     = 0.0f;
	WhipRetryCountdown = 0.0f;
	WhipConnectElapsed = 0.0f;   // arm the stuck-session watchdog
	WhipHealthyElapsed = 0.0f;
	return true;
}

void AStreamManagerRTSP::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	// Drain pending render requests so their fences complete before teardown.
	while (!RenderRequestQueue.IsEmpty())
	{
		FRenderRequestStreamRTSPStruct* Request = nullptr;
		RenderRequestQueue.Dequeue(Request);
		if (Request)
		{
			Request->RenderFence.Wait();
			delete Request;
			QueueSize--;
		}
	}

	CachedOverlayShared.Reset();
	if (WidgetRenderer)
	{
		delete WidgetRenderer;
		WidgetRenderer = nullptr;
	}
	OverlayWidgets.Empty();
	CompositeOverlaySlate.Reset();

	if (StreamerImpl)
	{
		StreamerImpl->Stop();
		delete StreamerImpl;
		StreamerImpl = nullptr;
	}

	if (WhipStreamerImpl)
	{
		WhipStreamerImpl->Stop();
		delete WhipStreamerImpl;
		WhipStreamerImpl = nullptr;
	}

	Super::EndPlay(EndPlayReason);
}

bool AStreamManagerRTSP::HasClient() const
{
	return StreamerImpl != nullptr && StreamerImpl->HasClient();
}

bool AStreamManagerRTSP::IsStreaming() const
{
	return HasClient() || (WhipStreamerImpl != nullptr && WhipStreamerImpl->IsRunning());
}

void AStreamManagerRTSP::Tick(float DeltaTime)
{
	Super::Tick(DeltaTime);

	// ── WHIP auto-retry ──────────────────────────────────────────────────────
	// The publish died (bus ERROR/EOS → IsRunning()==false) or never started
	// (e.g. ingress answered 503 "timed out while waiting for ICE candidate
	// gathering" during a burst of simultaneous rig start-ups). Re-create the
	// pipeline with capped exponential backoff: 2s → 4s → … → 30s.
	if (bEnableWebRtc && !WhipUrl.IsEmpty() && IsValid(CaptureComponent) &&
		(WhipStreamerImpl == nullptr || !WhipStreamerImpl->IsRunning()))
	{
		if (WhipRetryDelay <= 0.0f)
		{
			WhipRetryDelay     = WhipNextBackoff > 0.0f ? WhipNextBackoff : WhipRetryDelayInitial;
			WhipRetryCountdown = WhipRetryDelay;
			WhipNextBackoff    = FMath::Min(WhipRetryDelay * 2.0f, WhipRetryDelayMax);
			UE_LOG(LogStreamRTSP, Warning,
				TEXT("WHIP publish is down (url=%s); retrying in %.0fs."), *WhipUrl, WhipRetryDelay);
		}
		else
		{
			WhipRetryCountdown -= DeltaTime;
			if (WhipRetryCountdown <= 0.0f)
			{
				UE_LOG(LogStreamRTSP, Log, TEXT("WHIP publish retry (url=%s)…"), *WhipUrl);
				if (!StartWhipPublisher())
				{
					// Start() itself failed — schedule the next attempt, backed off.
					WhipRetryDelay     = FMath::Min(WhipRetryDelay * 2.0f, WhipRetryDelayMax);
					WhipRetryCountdown = WhipRetryDelay;
					WhipNextBackoff    = FMath::Min(WhipRetryDelay * 2.0f, WhipRetryDelayMax);
				}
				// On success the retry is disarmed; if the publish dies again
				// before WhipHealthyResetSec connected, the branch above re-arms
				// with WhipNextBackoff (4s, 8s, … 30s), not from 2s.
			}
		}
	}
	else if (bEnableWebRtc && WhipStreamerImpl != nullptr && WhipStreamerImpl->IsRunning() &&
		!WhipStreamerImpl->IsPeerConnected())
	{
		// ── Stuck-session watchdog ───────────────────────────────────────────
		// Running but never connected: the session hung in negotiation (no
		// error is ever posted). Restart it; a failed restart falls through to
		// the backoff retry above on the next tick.
		WhipConnectElapsed += DeltaTime;
		if (WhipConnectElapsed >= WhipConnectTimeout)
		{
			UE_LOG(LogStreamRTSP, Warning,
				TEXT("WHIP session not connected after %.0fs (url=%s); restarting publisher."),
				WhipConnectElapsed, *WhipUrl);
			StartWhipPublisher();
		}
	}
	else if (bEnableWebRtc && WhipStreamerImpl != nullptr && WhipStreamerImpl->IsRunning() &&
		WhipNextBackoff > 0.0f)
	{
		// Connected: once it has stayed up long enough, the next outage
		// starts from the short delay again.
		WhipHealthyElapsed += DeltaTime;
		if (WhipHealthyElapsed >= WhipHealthyResetSec)
		{
			WhipNextBackoff = 0.0f;
		}
	}

	// ── Self-driven capture cadence ──────────────────────────────────────────
	// Only burn GPU on readback while someone needs the frames: an RTSP client is
	// watching, OR the WHIP pipeline is publishing (it has no per-client gate).
	const bool bNeedFrames = IsStreaming();

	// bCaptureEveryFrame captures are rendered by USceneCaptureComponent::
	// UpdateDeferredCaptures, which the engine calls only from
	// BeginRenderingViewFamily, i.e. while the game viewport renders the world.
	// With UGameViewportClient::bDisableWorldRendering that never happens, so
	// render the capture ourselves (CaptureScene) at the stream cadence below.
	const UGameViewportClient* Viewport = GetWorld() ? GetWorld()->GetGameViewport() : nullptr;
	const bool bManualCapture = Viewport && Viewport->bDisableWorldRendering;

	// Gate the SceneCapture render itself, not just the readback: with
	// bCaptureEveryFrame stuck on, the capture costs a full extra scene render
	// per engine frame even with zero consumers (measured: "idle" ~= "rtsp").
	USceneCaptureComponent2D* Capture = IsValid(CaptureComponent) ? CaptureComponent->GetCaptureComponent2D() : nullptr;
	if (Capture)
	{
		const bool bEveryFrame = bNeedFrames && !bManualCapture;
		if (Capture->bCaptureEveryFrame != bEveryFrame)
		{
			Capture->bCaptureEveryFrame = bEveryFrame;
		}
		// Manual captures keep no view state unless asked to: without it TAA
		// history and auto-exposure restart on every frame. Only ever turned on,
		// never forced off, so a value the user set on the capture is kept.
		if (bManualCapture && !Capture->bAlwaysPersistRenderingState)
		{
			Capture->bAlwaysPersistRenderingState = true;
		}
	}

	const float Interval = 1.0f / FMath::Max(1, TargetFPS);
	if (bNeedFrames)
	{
		CaptureAccumulator += DeltaTime;
		// Cap to avoid a capture storm after a long hitch.
		if (CaptureAccumulator > Interval * 4.0f)
		{
			CaptureAccumulator = Interval;
		}
		if (CaptureAccumulator >= Interval)
		{
			CaptureAccumulator -= Interval;
			if (bManualCapture && Capture)
			{
				Capture->CaptureScene();   // enqueued before the readback below
			}
			CaptureNonBlocking();
		}
	}
	else
	{
		CaptureAccumulator = 0.0f;
	}

	// ── Queue overflow guard (memory-leak protection) ─────────────────────────
	if (QueueSize.load() > 10)
	{
		UE_LOG(LogStreamRTSP, Error, TEXT("RenderRequestQueue overflow (size=%d); draining."), QueueSize.load());
		while (!RenderRequestQueue.IsEmpty())
		{
			FRenderRequestStreamRTSPStruct* Request = nullptr;
			RenderRequestQueue.Dequeue(Request);
			if (Request) { delete Request; QueueSize--; }
		}
		return;
	}

	if (RenderRequestQueue.IsEmpty())
	{
		return;
	}

	// ── Keep only the newest completed readback; discard stale ones ───────────
	FRenderRequestStreamRTSPStruct* LatestReady = nullptr;
	while (!RenderRequestQueue.IsEmpty())
	{
		FRenderRequestStreamRTSPStruct* Candidate = nullptr;
		RenderRequestQueue.Peek(Candidate);
		if (!Candidate) break;
		if (!Candidate->RenderFence.IsFenceComplete()) break;  // still GPU-pending

		RenderRequestQueue.Pop();
		QueueSize--;

		if (LatestReady) { delete LatestReady; }
		LatestReady = Candidate;
	}

	if (!LatestReady)
	{
		return;
	}

	// ── Alpha-composite overlay onto the scene image ──────────────────────────
	const TArray<FColor>* OverlaySrc = nullptr;
	if (LatestReady->bHasOverlay)
	{
		OverlaySrc = LatestReady->bFreshOverlay ? &LatestReady->OverlayImage
		                                        : LatestReady->CachedOverlay.Get();
	}
	if (OverlaySrc && OverlaySrc->Num() == LatestReady->Image.Num())
	{
		const int32   PixelCount  = LatestReady->Image.Num();
		FColor*       SceneData   = LatestReady->Image.GetData();
		const FColor* OverlayData = OverlaySrc->GetData();

		// 2M pixels per 1080p frame — blend in parallel chunks instead of a
		// single game-thread loop.
		const int32 ChunkSize = 64 * 1024;
		const int32 NumChunks = FMath::DivideAndRoundUp(PixelCount, ChunkSize);
		ParallelFor(NumChunks, [SceneData, OverlayData, PixelCount, ChunkSize](int32 Chunk)
		{
			const int32 End = FMath::Min((Chunk + 1) * ChunkSize, PixelCount);
			for (int32 i = Chunk * ChunkSize; i < End; ++i)
			{
				const uint8 A = OverlayData[i].A;
				if (A == 0) continue;
				if (A == 255)
				{
					SceneData[i] = OverlayData[i];
				}
				else
				{
					const uint32 InvA = 255 - A;
					SceneData[i].R = (uint8)((OverlayData[i].R * A + SceneData[i].R * InvA + 127) / 255);
					SceneData[i].G = (uint8)((OverlayData[i].G * A + SceneData[i].G * InvA + 127) / 255);
					SceneData[i].B = (uint8)((OverlayData[i].B * A + SceneData[i].B * InvA + 127) / 255);
					SceneData[i].A = 255;
				}
			}
		});

		// A fresh overlay readback becomes the new shared cache (moved, not copied).
		if (LatestReady->bFreshOverlay)
		{
			CachedOverlayShared = MakeShared<TArray<FColor>, ESPMode::ThreadSafe>(MoveTemp(LatestReady->OverlayImage));
		}
	}

	// ── Push the BGRA frame into the GStreamer appsrc(s) ──────────────────────
	// FColor is laid out B,G,R,A in memory → matches the appsrc "BGRA" caps.
	// The pixels are MOVED into a refcounted owner and wrapped zero-copy into a
	// GstBuffer per pipeline (each keeps its own PTS) — no per-sink memcpy.
	if (LatestReady->Image.Num() > 0)
	{
		const int32 SizeBytes = LatestReady->Image.Num() * (int32)sizeof(FColor);
		const int32 NumSinks  = (StreamerImpl ? 1 : 0) + (WhipStreamerImpl ? 1 : 0);
		if (NumSinks > 0)
		{
			FSharedFrameOwner* FrameOwner = new FSharedFrameOwner(MoveTemp(LatestReady->Image), NumSinks);
			const uint8_t* const Pixels = reinterpret_cast<const uint8_t*>(FrameOwner->Pixels.GetData());

			if (StreamerImpl)
			{
				StreamerImpl->PushFrameZeroCopy(Pixels, SizeBytes, FrameOwner, &FSharedFrameOwner::Release);
			}
			if (WhipStreamerImpl)
			{
				WhipStreamerImpl->PushFrameZeroCopy(Pixels, SizeBytes, FrameOwner, &FSharedFrameOwner::Release);
			}
			FrameCounter++;
		}
	}

	delete LatestReady;
}

void AStreamManagerRTSP::SetupCaptureComponent()
{
	if (!IsValid(CaptureComponent))
	{
		UE_LOG(LogStreamRTSP, Error, TEXT("SetupCaptureComponent: CaptureComponent is not valid!"));
		return;
	}

	UTextureRenderTarget2D* RenderTarget2D = NewObject<UTextureRenderTarget2D>(this);
	RenderTarget2D->RenderTargetFormat = ETextureRenderTargetFormat::RTF_RGBA8;
	RenderTarget2D->InitCustomFormat(FrameWidth, FrameHeight, PF_B8G8R8A8, true); // LDR, no HDR overhead
	RenderTarget2D->bGPUSharedFlag = true;

	USceneCaptureComponent2D* Capture = CaptureComponent->GetCaptureComponent2D();
	Capture->TextureTarget = RenderTarget2D;
	Capture->CaptureSource = ESceneCaptureSource::SCS_FinalColorLDR;
	Capture->TextureTarget->TargetGamma = GEngine->GetDisplayGamma();
	Capture->ShowFlags.SetTemporalAA(true);
	// The capture render is expensive (a second full scene render). Keep it OFF
	// until a consumer appears — Tick() toggles bCaptureEveryFrame with
	// IsStreaming(). bCaptureOnMovement would sneak captures back in while idle.
	Capture->bCaptureEveryFrame = false;
	Capture->bCaptureOnMovement = false;

	UE_LOG(LogStreamRTSP, Verbose, TEXT("RTSP capture render target initialised (%dx%d)"), FrameWidth, FrameHeight);
}

void AStreamManagerRTSP::CaptureNonBlocking()
{
	if (!IsValid(CaptureComponent))
	{
		UE_LOG(LogStreamRTSP, Error, TEXT("CaptureNonBlocking: CaptureComponent was not valid!"));
		return;
	}

	if (QueueSize.load() > 5)
	{
		UE_LOG(LogStreamRTSP, Verbose, TEXT("CaptureNonBlocking: skipping, queue size %d"), QueueSize.load());
		return;
	}

	USceneCaptureComponent2D* Capture = CaptureComponent->GetCaptureComponent2D();
	Capture->TextureTarget->TargetGamma = GEngine->GetDisplayGamma();

	FTextureRenderTargetResource* RenderTargetResource = Capture->TextureTarget->GameThread_GetRenderTargetResource();

	struct FReadSurfaceContext
	{
		FRenderTarget*          SrcRenderTarget;
		TArray<FColor>*         OutData;
		FIntRect                Rect;
		FReadSurfaceDataFlags   Flags;
	};

	FRenderRequestStreamRTSPStruct* RenderRequest = new FRenderRequestStreamRTSPStruct();

	// ── Overlay: draw every frame (cheap), throttle GPU readback ──────────────
	bool bFreshOverlayRender = false;
	if (CompositeOverlaySlate.IsValid() && WidgetRenderer != nullptr && OverlayRenderTarget)
	{
		FTextureRenderTargetResource* OverlayResource = OverlayRenderTarget->GameThread_GetRenderTargetResource();
		if (OverlayResource)
		{
			WidgetRenderer->DrawWidget(OverlayResource, CompositeOverlaySlate.ToSharedRef(),
				FVector2D(FrameWidth, FrameHeight), GetWorld()->GetDeltaSeconds());

			OverlayDrawCount++;
			OverlayFrameCounter++;
			if (OverlayFrameCounter >= OverlayRefreshInterval)
			{
				OverlayFrameCounter = 0;
				bFreshOverlayRender = true;
				RenderRequest->bHasOverlay = true;
				RenderRequest->bFreshOverlay = true;
			}
			else if (CachedOverlayShared.IsValid() && CachedOverlayShared->Num() > 0)
			{
				RenderRequest->CachedOverlay = CachedOverlayShared;   // ref only, no pixel copy
				RenderRequest->bHasOverlay = true;
			}
		}
	}

	FReadSurfaceContext ReadSurfaceContext = {
		RenderTargetResource,
		&(RenderRequest->Image),
		FIntRect(0, 0, RenderTargetResource->GetSizeXY().X, RenderTargetResource->GetSizeXY().Y),
		FReadSurfaceDataFlags(RCM_UNorm, CubeFace_MAX)
	};

	ENQUEUE_RENDER_COMMAND(RTSPSceneReadback)(
		[ReadSurfaceContext](FRHICommandListImmediate& RHICmdList)
		{
			RHICmdList.ReadSurfaceData(
				ReadSurfaceContext.SrcRenderTarget->GetRenderTargetTexture(),
				ReadSurfaceContext.Rect,
				*ReadSurfaceContext.OutData,
				ReadSurfaceContext.Flags);
		});

	if (bFreshOverlayRender)
	{
		FTextureRenderTargetResource* OverlayResource = OverlayRenderTarget->GameThread_GetRenderTargetResource();
		FReadSurfaceContext OverlayContext = {
			OverlayResource,
			&(RenderRequest->OverlayImage),
			FIntRect(0, 0, OverlayResource->GetSizeXY().X, OverlayResource->GetSizeXY().Y),
			FReadSurfaceDataFlags(RCM_UNorm, CubeFace_MAX)
		};

		ENQUEUE_RENDER_COMMAND(RTSPOverlayReadback)(
			[OverlayContext](FRHICommandListImmediate& RHICmdList)
			{
				RHICmdList.ReadSurfaceData(
					OverlayContext.SrcRenderTarget->GetRenderTargetTexture(),
					OverlayContext.Rect,
					*OverlayContext.OutData,
					OverlayContext.Flags);
			});
	}

	RenderRequestQueue.Enqueue(RenderRequest);
	QueueSize++;
	RenderRequest->RenderFence.BeginFence();
}

void AStreamManagerRTSP::SetStreamResolution(int32 NewWidth, int32 NewHeight)
{
	// H.264 requires even dimensions; clamp to sane bounds.
	NewWidth  = FMath::Clamp(NewWidth  & ~1, 16, 7680);
	NewHeight = FMath::Clamp(NewHeight & ~1, 16, 4320);

	if (NewWidth == FrameWidth && NewHeight == FrameHeight)
	{
		return;
	}

	UE_LOG(LogStreamRTSP, Log, TEXT("Stream resolution %dx%d -> %dx%d"),
		FrameWidth, FrameHeight, NewWidth, NewHeight);

	// 1) Discard in-flight readbacks while the render target is still the old size
	//    (their FIntRect matches the current target, so no out-of-bounds read).
	DrainRenderQueue();

	// 2) Resize the capture (and overlay) render targets to the new size.
	FrameWidth  = NewWidth;
	FrameHeight = NewHeight;
	UpdateRenderTargetAfterFrameSizeChanged();

	// 3) RTSP renegotiates the live caps (the session stays alive and the player
	//    recovers on the forced keyframe); WHIP restarts or renegotiates per
	//    bRestartWhipOnResize.
	if (StreamerImpl)
	{
		StreamerImpl->SetResolution(NewWidth, NewHeight);
	}
	if (WhipStreamerImpl)
	{
		if (bRestartWhipOnResize)
		{
			// A fresh session publishes the new size from its first frame. If the
			// restart fails, the Tick retry brings it back with backoff.
			UE_LOG(LogStreamRTSP, Log, TEXT("Restarting WHIP publish at %dx%d"), NewWidth, NewHeight);
			StartWhipPublisher();
		}
		else
		{
			WhipStreamerImpl->SetResolution(NewWidth, NewHeight);
		}
	}
}

void AStreamManagerRTSP::DrainRenderQueue()
{
	while (!RenderRequestQueue.IsEmpty())
	{
		FRenderRequestStreamRTSPStruct* Request = nullptr;
		RenderRequestQueue.Dequeue(Request);
		if (Request)
		{
			Request->RenderFence.Wait();
			delete Request;
			QueueSize--;
		}
	}
	CachedOverlayShared.Reset();   // old-size overlay cache is no longer valid
}

void AStreamManagerRTSP::UpdateRenderTargetAfterFrameSizeChanged()
{
	if (!IsValid(CaptureComponent))
	{
		UE_LOG(LogStreamRTSP, Error, TEXT("UpdateRenderTargetAfterFrameSizeChanged: CaptureComponent is not valid!"));
		return;
	}

	CaptureComponent->GetCaptureComponent2D()->TextureTarget->InitCustomFormat(FrameWidth, FrameHeight, PF_B8G8R8A8, true);

	if (CompositeOverlaySlate.IsValid())
	{
		if (!OverlayRenderTarget)
		{
			OverlayRenderTarget = NewObject<UTextureRenderTarget2D>(this);
		}
		OverlayRenderTarget->RenderTargetFormat = ETextureRenderTargetFormat::RTF_RGBA8;
		OverlayRenderTarget->ClearColor = FLinearColor::Transparent;
		OverlayRenderTarget->bGPUSharedFlag = true;
		OverlayRenderTarget->InitCustomFormat(FrameWidth, FrameHeight, PF_B8G8R8A8, true);
	}
}

void AStreamManagerRTSP::SetOverlayWidget(UUserWidget* InWidget)
{
	// Back-compat single-overlay convenience: replace whatever is there.
	ClearOverlayWidgets();
	if (InWidget)
	{
		AddOverlayWidget(InWidget);
	}
}

void AStreamManagerRTSP::AddOverlayWidget(UUserWidget* InWidget)
{
	if (!InWidget || OverlayWidgets.Contains(InWidget))
	{
		return;
	}
	OverlayWidgets.Add(InWidget);
	EnsureOverlayResources();
	RebuildCompositeOverlay();
	UE_LOG(LogStreamRTSP, Verbose, TEXT("Overlay added (%d total)"), OverlayWidgets.Num());
}

void AStreamManagerRTSP::RemoveOverlayWidget(UUserWidget* InWidget)
{
	if (InWidget && OverlayWidgets.Remove(InWidget) > 0)
	{
		RebuildCompositeOverlay();
		UE_LOG(LogStreamRTSP, Verbose, TEXT("Overlay removed (%d left)"), OverlayWidgets.Num());
	}
}

void AStreamManagerRTSP::ClearOverlayWidgets()
{
	OverlayWidgets.Empty();
	CompositeOverlaySlate.Reset();
}

void AStreamManagerRTSP::EnsureOverlayResources()
{
	if (!WidgetRenderer)
	{
		WidgetRenderer = new FWidgetRenderer(/*bUseGammaCorrection=*/true);
	}
	if (!OverlayRenderTarget)
	{
		OverlayRenderTarget = NewObject<UTextureRenderTarget2D>(this);
		OverlayRenderTarget->RenderTargetFormat = ETextureRenderTargetFormat::RTF_RGBA8;
		OverlayRenderTarget->ClearColor = FLinearColor::Transparent;
		OverlayRenderTarget->bGPUSharedFlag = true;
		OverlayRenderTarget->InitCustomFormat(FrameWidth, FrameHeight, PF_B8G8R8A8, true);
	}
}

void AStreamManagerRTSP::RebuildCompositeOverlay()
{
	// Drop any widgets that were GC'd.
	OverlayWidgets.RemoveAll([](UUserWidget* W) { return !IsValid(W); });

	if (OverlayWidgets.Num() == 0)
	{
		CompositeOverlaySlate.Reset();
		return;
	}

	// Stack every overlay into one SOverlay so a single DrawWidget pass
	// composites them all (add order = z-order; later widgets draw on top).
	TSharedRef<SOverlay> Composite = SNew(SOverlay);
	for (UUserWidget* W : OverlayWidgets)
	{
		Composite->AddSlot()
		[
			W->TakeWidget()
		];
	}
	CompositeOverlaySlate = Composite;
}
