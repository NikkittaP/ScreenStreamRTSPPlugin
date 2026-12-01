// Copyright (c) 2026 Nikita Petrov (https://github.com/NikkittaP)
// SPDX-License-Identifier: MIT
//
// Captures a SceneCapture2D render target (with optional Slate overlay
// compositing) and publishes it over RTSP, WebRTC (WHIP), or both:
//
//   RTSP    — embedded GStreamer rtsp-server, in-plugin H.264 encode, binds one
//             TCP port, encodes only while a client is connected.
//   WebRTC  — whipclientsink publishes to a WHIP ingest, binds no port, encodes
//             continuously while enabled (adaptive bitrate via GCC).
//
// The transport is chosen with StreamMode (editor) or SetStreamMode() (code);
// both map onto the bEnableRtsp / bEnableWebRtc flags this actor reads.
// H.264/RTSP sibling of AStreamManagerMJPEG.

#pragma once

class ASceneCapture2D;
class UUserWidget;
class UTextureRenderTarget2D;
class FWidgetRenderer;
class SWidget;
class FRTSPStreamerImpl;
class FWhipStreamerImpl;

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "Containers/Queue.h"
#include "Widgets/SWidget.h"
#include <atomic>

DECLARE_LOG_CATEGORY_EXTERN(LogStreamRTSP, Log, All);

#include "StreamManagerRTSP.generated.h"

/**
 * Which transport(s) the manager publishes the captured frames on.
 *
 * This is the editor-facing selector. At runtime the two independent flags
 * `bEnableRtsp` / `bEnableWebRtc` remain the source of truth (so existing C++ /
 * Blueprint code that sets them directly keeps working unchanged). Editing the
 * mode writes the flags; the flags are re-read back into the mode on load and at
 * BeginPlay. For an always-accurate answer use GetStreamMode(), which derives it
 * from the flags on the spot.
 */
UENUM(BlueprintType)
enum class EScreenStreamMode : uint8
{
	/** Embedded RTSP server only. Frames are encoded only while a client is
	 *  connected. This is the plugin's original, default behaviour. */
	RtspOnly       UMETA(DisplayName = "RTSP only"),

	/** WebRTC publish only, via WHIP. No TCP port is bound, so any number of
	 *  managers can coexist in one process (one per camera). Publishes
	 *  continuously while enabled — a WHIP ingest has no "client connected"
	 *  signal to gate on. Requires WhipUrl. */
	WebRtcOnly     UMETA(DisplayName = "WebRTC (WHIP) only"),

	/** Both at once: the same captured frame is pushed to the RTSP server and to
	 *  the WHIP ingest (zero-copy, one encode per transport). */
	RtspAndWebRtc  UMETA(DisplayName = "RTSP + WebRTC (WHIP)"),

	/** Neither transport. The actor still owns its capture setup but never
	 *  encodes — useful to park a configured camera without streaming it. */
	Disabled       UMETA(DisplayName = "Disabled (no transport)")
};

USTRUCT()
struct FRenderRequestStreamRTSPStruct
{
	GENERATED_BODY()

	TArray<FColor>      Image;
	TArray<FColor>      OverlayImage;
	bool                bHasOverlay = false;
	/** True when OverlayImage was freshly read back for this request (not cached). */
	bool                bFreshOverlay = false;
	/** Overlay pixels shared from the manager's cache — a ref, not a per-frame copy. */
	TSharedPtr<const TArray<FColor>, ESPMode::ThreadSafe> CachedOverlay;
	FRenderCommandFence RenderFence;

	FRenderRequestStreamRTSPStruct() {}
};

/**
 * Streams one ASceneCapture2D over RTSP and/or WebRTC (WHIP).
 *
 * Point it at a Scene Capture 2D, pick a Stream Mode, press Play — the actor
 * self-drives capture at Target FPS while a consumer is present, alpha-composites
 * any UMG overlays you add, and can change resolution at runtime.
 *
 * The two transports are independent: RTSP runs an embedded GStreamer
 * rtsp-server (one TCP port per actor, encodes only while a client is
 * connected); WebRTC publishes continuously to a WHIP ingest and binds no port,
 * so any number of WebRTC-only actors can run side by side.
 */
UCLASS(Blueprintable, meta = (DisplayName = "Stream Manager (RTSP / WebRTC)"))
class SCREENSTREAMRTSPPLUGIN_API AStreamManagerRTSP : public AActor
{
	GENERATED_BODY()

public:
	AStreamManagerRTSP();

	// ══ 1. Source ════════════════════════════════════════════════════════════
	/** The Scene Capture 2D whose render is streamed. Its render target is
	 *  created and resized by this actor — do not assign one yourself. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Stream|Source",
		meta = (DisplayName = "Capture Component (Scene Capture 2D)"))
	ASceneCapture2D* CaptureComponent = nullptr;

	// ══ 2. Transport ═════════════════════════════════════════════════════════
	/** Which transport(s) to publish on. Picking a mode here sets the
	 *  `bEnableRtsp` / `bEnableWebRtc` flags below, which are what the actor
	 *  actually reads at BeginPlay. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Stream|Transport",
		meta = (DisplayName = "Stream Mode"))
	EScreenStreamMode StreamMode = EScreenStreamMode::RtspOnly;

	/** Resolved flag: start the embedded RTSP server. Set from StreamMode, or
	 *  directly from C++/Blueprint (SetStreamMode() is the preferred API); this is
	 *  what BeginPlay reads. Shown read-only — edit Stream Mode above. */
	UPROPERTY(VisibleAnywhere, BlueprintReadWrite, AdvancedDisplay, Category = "Stream|Transport",
		meta = (DisplayName = "Resolved: RTSP enabled"))
	bool bEnableRtsp = true;

	/** Resolved flag: publish over WebRTC/WHIP. Independent of bEnableRtsp — both
	 *  may be on. Needs a non-empty WhipUrl to do anything. */
	UPROPERTY(VisibleAnywhere, BlueprintReadWrite, AdvancedDisplay, Category = "Stream|Transport",
		meta = (DisplayName = "Resolved: WebRTC enabled"))
	bool bEnableWebRtc = false;

	// ══ 3. Video (shared by every transport) ═════════════════════════════════
	/** Capture + stream width in pixels. Rounded down to even (H.264). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Stream|Video",
		meta = (ClampMin = "16", ClampMax = "7680", UIMin = "320", UIMax = "3840"))
	int32 FrameWidth = 1920;

	/** Capture + stream height in pixels. Rounded down to even (H.264). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Stream|Video",
		meta = (ClampMin = "16", ClampMax = "4320", UIMin = "240", UIMax = "2160"))
	int32 FrameHeight = 1080;

	/** Capture / publish cadence. The actor self-drives capture at this rate
	 *  while a consumer is present; it does not depend on the engine frame rate. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Stream|Video",
		meta = (DisplayName = "Target FPS", ClampMin = "1", ClampMax = "120", UIMin = "5", UIMax = "60"))
	int32 TargetFPS = 30;

	// ══ 4. RTSP ══════════════════════════════════════════════════════════════
	/** TCP port the embedded RTSP server binds. One port per process — give each
	 *  manager its own port, or run the extra ones as WebRTC-only. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Stream|RTSP",
		meta = (ClampMin = "1", ClampMax = "65535", UIMin = "1024", UIMax = "65535",
			EditCondition = "StreamMode == EScreenStreamMode::RtspOnly || StreamMode == EScreenStreamMode::RtspAndWebRtc",
			EditConditionHides))
	int32 ServerPort = 8554;

	/** RTSP mount path; the full URL is rtsp://<host>:<ServerPort><MountPoint>. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Stream|RTSP",
		meta = (EditCondition = "StreamMode == EScreenStreamMode::RtspOnly || StreamMode == EScreenStreamMode::RtspAndWebRtc",
			EditConditionHides))
	FString MountPoint = TEXT("/cam0");

	/** Target bitrate of the RTSP H.264 encoder. **RTSP only** — the WebRTC path
	 *  runs its own congestion-controlled encoder (see Stream|WebRTC). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Stream|RTSP",
		meta = (DisplayName = "Target Bitrate (kbps)", ClampMin = "100", ClampMax = "100000",
			UIMin = "1000", UIMax = "20000",
			EditCondition = "StreamMode == EScreenStreamMode::RtspOnly || StreamMode == EScreenStreamMode::RtspAndWebRtc",
			EditConditionHides))
	int32 TargetBitrateKbps = 8000;

	/** Prefer an NVENC encoder (auto-picked: nvautogpuh264enc → nvcudah264enc →
	 *  nvh264enc), falling back to x264enc when none is available. **RTSP only.** */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Stream|RTSP",
		meta = (DisplayName = "Use Hardware Encoder (NVENC)",
			EditCondition = "StreamMode == EScreenStreamMode::RtspOnly || StreamMode == EScreenStreamMode::RtspAndWebRtc",
			EditConditionHides))
	bool bUseHardwareEncoder = true;

	// ══ 5. WebRTC / WHIP ═════════════════════════════════════════════════════
	/** Full WHIP ingest URL INCLUDING the stream key, e.g.
	 *  http://host:8080/w/<STREAM_KEY>. Empty disables the WebRTC publish even
	 *  when the mode selects it. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Stream|WebRTC",
		meta = (DisplayName = "WHIP URL",
			EditCondition = "StreamMode == EScreenStreamMode::WebRtcOnly || StreamMode == EScreenStreamMode::RtspAndWebRtc",
			EditConditionHides))
	FString WhipUrl;

	/** Optional Bearer token (signaller::auth-token) for ingests that pass the
	 *  stream key out-of-band instead of in the URL path. Leave empty otherwise. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Stream|WebRTC",
		meta = (DisplayName = "WHIP Auth Token (optional)",
			EditCondition = "StreamMode == EScreenStreamMode::WebRtcOnly || StreamMode == EScreenStreamMode::RtspAndWebRtc",
			EditConditionHides))
	FString WhipAuthToken;

	/** Congestion-control floor for the WebRTC encoder. The estimator will not
	 *  drop below this even on transient loss. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Stream|WebRTC",
		meta = (DisplayName = "Min Bitrate (kbps)", ClampMin = "100", ClampMax = "100000",
			UIMin = "500", UIMax = "10000",
			EditCondition = "StreamMode == EScreenStreamMode::WebRtcOnly || StreamMode == EScreenStreamMode::RtspAndWebRtc",
			EditConditionHides))
	int32 WebRtcMinBitrateKbps = 1000;

	/** Initial bitrate seeded into the congestion-control estimator. Without a
	 *  seed the first seconds of every publish are visibly blocky while GCC ramps. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Stream|WebRTC",
		meta = (DisplayName = "Start Bitrate (kbps)", ClampMin = "100", ClampMax = "100000",
			UIMin = "1000", UIMax = "20000",
			EditCondition = "StreamMode == EScreenStreamMode::WebRtcOnly || StreamMode == EScreenStreamMode::RtspAndWebRtc",
			EditConditionHides))
	int32 WebRtcStartBitrateKbps = 3000;

	/** Congestion-control ceiling for the WebRTC encoder. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Stream|WebRTC",
		meta = (DisplayName = "Max Bitrate (kbps)", ClampMin = "100", ClampMax = "100000",
			UIMin = "2000", UIMax = "20000",
			EditCondition = "StreamMode == EScreenStreamMode::WebRtcOnly || StreamMode == EScreenStreamMode::RtspAndWebRtc",
			EditConditionHides))
	int32 WebRtcMaxBitrateKbps = 6000;

	/** Codec(s) offered over WHIP (GStreamer caps, ';'-separated). H.264 is
	 *  encoded on NVENC; without a restriction LiveKit picks software VP8.
	 *  Empty = offer every codec the sink has. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Stream|WebRTC",
		meta = (DisplayName = "Video Codec Caps",
			EditCondition = "StreamMode == EScreenStreamMode::WebRtcOnly || StreamMode == EScreenStreamMode::RtspAndWebRtc",
			EditConditionHides))
	FString WebRtcVideoCaps = TEXT("video/x-h264");

	/** What SetStreamResolution() does to the WHIP publish. true = restart the
	 *  publisher at the new size (the viewer gets a fresh track at the new
	 *  resolution after ~1 s); false = renegotiate the live appsrc caps in place,
	 *  which webrtcsink does not reliably pass to the remote side. RTSP is always
	 *  renegotiated in place. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Stream|WebRTC",
		meta = (DisplayName = "Restart WHIP On Resize",
			EditCondition = "StreamMode == EScreenStreamMode::WebRtcOnly || StreamMode == EScreenStreamMode::RtspAndWebRtc",
			EditConditionHides))
	bool bRestartWhipOnResize = true;

	/** STUN server for WHIP ICE gathering (stun://host:port). Empty = none:
	 *  gathering then finishes at once, and the ingress still learns our address.
	 *  Set one only if a network really needs server-reflexive candidates. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Stream|WebRTC",
		meta = (DisplayName = "STUN Server",
			EditCondition = "StreamMode == EScreenStreamMode::WebRtcOnly || StreamMode == EScreenStreamMode::RtspAndWebRtc",
			EditConditionHides))
	FString WebRtcStunServer;

	// ══ 6. Overlay ═══════════════════════════════════════════════════════════
	// Any number of UMG widgets can be alpha-composited into the stream. They are
	// rendered off-screen at the frame size — do NOT add them to the viewport, and
	// give each stream its own widget instance (a widget has one parent).
	/** Render target the overlays are drawn into. Created and resized by the
	 *  actor; exposed for advanced use (e.g. debugging the overlay pass). */
	UPROPERTY(BlueprintReadWrite, Category = "Stream|Overlay")
	UTextureRenderTarget2D* OverlayRenderTarget = nullptr;

	/** Replace all overlays with a single widget (back-compat convenience). */
	UFUNCTION(BlueprintCallable, Category = "Stream|Overlay")
	void SetOverlayWidget(UUserWidget* InWidget);

	/** Add an overlay widget. Multiple overlays are composited (stacked, add order = z-order). */
	UFUNCTION(BlueprintCallable, Category = "Stream|Overlay")
	void AddOverlayWidget(UUserWidget* InWidget);

	/** Remove a previously added overlay widget. */
	UFUNCTION(BlueprintCallable, Category = "Stream|Overlay")
	void RemoveOverlayWidget(UUserWidget* InWidget);

	/** Remove all overlay widgets. */
	UFUNCTION(BlueprintCallable, Category = "Stream|Overlay")
	void ClearOverlayWidgets();

	/** How often (in captured frames) the overlay is read back from the GPU. The
	 *  widget is redrawn every frame regardless; 1 = read back every frame,
	 *  higher values reuse the last readback and trade overlay latency for GPU
	 *  bandwidth (useful with several streams on one GPU). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Stream|Overlay",
		meta = (DisplayName = "Overlay Refresh Interval (frames)", ClampMin = "1", ClampMax = "30", UIMin = "1", UIMax = "10"))
	int32 OverlayRefreshInterval = 1;

	// ══ 7. Diagnostics ═══════════════════════════════════════════════════════
	/** Extra per-frame logging on the LogStreamRTSP category. */
	UPROPERTY(EditAnywhere, Category = "Stream|Diagnostics")
	bool VerboseLogging = false;

	// ── Transport mode API ────────────────────────────────────────────────────
	/** Select the transport(s) and update the underlying flags. Call before
	 *  BeginPlay (e.g. on a deferred-spawned actor); changing it later does not
	 *  restart a running pipeline. */
	UFUNCTION(BlueprintCallable, Category = "Stream|Transport")
	void SetStreamMode(EScreenStreamMode NewMode);

	/** The mode implied by the current flags. Accurate even when bEnableRtsp /
	 *  bEnableWebRtc were set directly instead of via SetStreamMode(). */
	UFUNCTION(BlueprintPure, Category = "Stream|Transport")
	EScreenStreamMode GetStreamMode() const;

	/** The configured URL — rtsp://<host>:<ServerPort><MountPoint> — or empty when
	 *  RTSP is disabled. `Host` defaults to "localhost"; pass the machine's
	 *  reachable address for a URL you can hand to a remote player. Reflects the
	 *  configuration, not liveness: a server that failed to bind still reports its
	 *  URL (the failure is logged, and HasClient() stays false). */
	UFUNCTION(BlueprintPure, Category = "Stream|RTSP")
	FString GetRtspUrl(const FString& Host = TEXT("localhost")) const;

	/** True while the WebRTC/WHIP pipeline is actually publishing (not merely
	 *  enabled — a failed publish reports false and is retried automatically). */
	UFUNCTION(BlueprintPure, Category = "Stream|WebRTC")
	bool IsWebRtcPublishing() const;

	/** Re-init the capture (and overlay) render targets after FrameWidth /
	 *  FrameHeight were changed directly. Prefer SetStreamResolution(), which
	 *  also renegotiates the live pipelines. */
	UFUNCTION(BlueprintCallable, Category = "Stream|Video")
	void UpdateRenderTargetAfterFrameSizeChanged();

	/** Change the capture + stream resolution at runtime (e.g. to match the active
	 *  sensor). Resizes the render target, discards stale readbacks, renegotiates
	 *  the live RTSP caps (clients recover on the next keyframe) and restarts the
	 *  WHIP publish at the new size (see bRestartWhipOnResize). Dimensions are
	 *  clamped and rounded to even (H.264). No-op if unchanged. */
	UFUNCTION(BlueprintCallable, Category = "Stream|Video")
	void SetStreamResolution(int32 NewWidth, int32 NewHeight);

	/** True while at least one RTSP client is connected. Always false when RTSP
	 *  is disabled — use IsStreaming() for the transport-agnostic question. */
	UFUNCTION(BlueprintPure, Category = "Stream|RTSP")
	bool HasClient() const;

	/** True while frames are needed by *any* consumer: an RTSP client is connected
	 *  OR the WebRTC/WHIP pipeline is publishing (which has no per-client gate).
	 *  Drives capture cadence and overlay refresh. */
	UFUNCTION(BlueprintPure, Category = "Stream")
	bool IsStreaming() const;

protected:
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void PostLoad() override;
	virtual void PostInitProperties() override;
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif

	/** StreamMode → bEnableRtsp / bEnableWebRtc (editor edits, SetStreamMode). */
	void ApplyStreamModeToFlags();
	/** bEnableRtsp / bEnableWebRtc → StreamMode (loading assets saved before the
	 *  mode existed, and keeping the dropdown honest after direct flag writes). */
	void SyncStreamModeFromFlags();

	void SetupCaptureComponent();

	/** Wait out and discard all pending readbacks (used on resolution change). */
	void DrainRenderQueue();

	// Pimpl hiding the GStreamer streamer. Raw pointer (not TUniquePtr) so the
	// UCLASS's generated destructor / vtable-helper ctor never needs the complete
	// type. Created in BeginPlay, deleted in EndPlay.
	FRTSPStreamerImpl* StreamerImpl = nullptr;

	// Optional WebRTC/WHIP sibling streamer fed from the same captured frames.
	// Same incomplete-type / raw-pointer reasoning as StreamerImpl. Created in
	// BeginPlay only when bEnableWebRtc && !WhipUrl.IsEmpty(), deleted in EndPlay.
	FWhipStreamerImpl* WhipStreamerImpl = nullptr;

	/** (Re)create WhipStreamerImpl and start publishing to WhipUrl. Returns
	 *  success. Used by BeginPlay and by the Tick auto-retry below. */
	bool StartWhipPublisher();

	// ── WHIP auto-retry ───────────────────────────────────────────────────────
	// A WHIP publish can die transiently (ingress 503 while ICE gathering, SFU
	// restart, network blip). The pipeline itself does not auto-restart (see
	// WhipStreamerImpl.cpp bus loop), so Tick re-creates it with a capped
	// exponential backoff. Without this, one failed rig stays black forever
	// while its siblings stream fine.
	float WhipRetryCountdown  = 0.0f;   // seconds until the next retry attempt
	float WhipRetryDelay      = 0.0f;   // current backoff (0 → not scheduled)
	static constexpr float WhipRetryDelayInitial = 2.0f;
	static constexpr float WhipRetryDelayMax     = 30.0f;
	// Backoff for the NEXT outage. Survives a successful Start(): a publish that
	// "starts" but dies within seconds (e.g. NVENC out of sessions → codec
	// discovery fails every time) must keep backing off instead of restarting
	// every 2 s forever. Cleared only after WhipHealthyResetSec of CONNECTED.
	float WhipNextBackoff     = 0.0f;
	float WhipHealthyElapsed  = 0.0f;   // seconds the current session has been connected
	static constexpr float WhipHealthyResetSec = 20.0f;

	// ── WHIP stuck-session watchdog ──────────────────────────────────────────
	// A whipclientsink session can hang before ICE gathering / the WHIP POST
	// (seen when several rigs start at the same instant) WITHOUT a bus error,
	// so IsRunning() stays true and the retry above never fires. If the peer
	// connection has not reached CONNECTED within WhipConnectTimeout seconds of
	// the start, the publisher is restarted.
	float WhipConnectElapsed = 0.0f;    // seconds since the current session started
	// A healthy session connects in ~1-2 s (local) / ~3 s (internet).
	static constexpr float WhipConnectTimeout = 8.0f;

	// Completed-readback queue (newest frame wins; stale frames are dropped).
	TQueue<FRenderRequestStreamRTSPStruct*> RenderRequestQueue;
	std::atomic<int32> QueueSize{0};

	int64 FrameCounter = 0;

	// Self-driven capture cadence accumulator.
	float CaptureAccumulator = 0.0f;

	// ── Overlay rendering state ───────────────────────────────────────────────
	// Raw pointer for the same incomplete-type reason as StreamerImpl.
	FWidgetRenderer* WidgetRenderer = nullptr;
	// Every overlay widget, composited (stacked) into CompositeOverlaySlate.
	UPROPERTY()
	TArray<UUserWidget*> OverlayWidgets;
	TSharedPtr<SWidget>  CompositeOverlaySlate;   // SOverlay wrapping OverlayWidgets
	// Last fresh overlay readback, shared with in-flight render requests
	// (TSharedPtr: compositing may consume it a few frames later).
	TSharedPtr<const TArray<FColor>, ESPMode::ThreadSafe> CachedOverlayShared;
	int32 OverlayFrameCounter = 0;
	int32 OverlayDrawCount = 0;

	// (Re)build CompositeOverlaySlate from OverlayWidgets; lazily create resources.
	void RebuildCompositeOverlay();
	void EnsureOverlayResources();

public:
	virtual void Tick(float DeltaTime) override;

	/** Enqueue a GPU readback of the capture (and overlay) for this frame. */
	UFUNCTION(BlueprintCallable, Category = "ImageCapture")
	void CaptureNonBlocking();
};
