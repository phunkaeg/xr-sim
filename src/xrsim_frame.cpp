// xr-sim: frame pacing, the per-frame snapshot, xrLocateViews, and the
// xrEndFrame layer capture.
//
// Threading, as the mod actually calls us (openxr_runtime.cpp):
//   xrWaitFrame   - the mod's dedicated pace thread, or the present thread when
//                   `vrpace thread off`
//   xrBeginFrame  - always the present thread, possibly long after its wait
//   xrEndFrame    - the present thread, sometimes on the NEXT present, sometimes
//                   never for a frame the mod deliberately holds open
// So nothing here may assume same-thread ordering, and no lock is held across a
// block. THE invariant:
//
//   NO WAIT IN THE SIM IS EVER UNBOUNDED.
//
// That is what makes step mode safe. The mod's present thread already abandons
// a pace wait after 200 ms (kPaceDeadlineFocusedMs), so an agent that walks away
// mid-step gates XR submission only - the game keeps running.

#include "xrsim_internal.h"

#include <cstring>
#include <thread>

namespace xrsim {

FrameGate g_gate;

namespace {

std::mutex g_snapMutex;
FrameSnapshot g_snapshot;
Rig g_committedRig;
constexpr size_t kSnapshotHistory = 16;
FrameSnapshot g_history[kSnapshotHistory];
size_t g_historyCount = 0;
size_t g_historyNext = 0;

std::mutex g_paceMutex;
std::condition_variable g_paceCv;
uint64_t g_frameIndex = 0;
XrTime g_nextDisplay = 0;
bool g_paceAbort = false;
uint64_t g_paceRevision = 0;
uint64_t g_sessionEpoch = 0;
bool g_hasPendingFrame = false;
FrameSnapshot g_pendingFrame;
FrameSnapshot g_begunFrame;

// The LOCAL space origin in the sim's world frame. `recenter` moves it onto the
// current head pose, which is what a real runtime does.
Pose g_localOrigin = pose_identity();

XrDuration period_ns() {
    const double hz = (g.pacing.hz > 1.0) ? g.pacing.hz : 1.0;
    return static_cast<XrDuration>(1000000000.0 / hz);
}

// Build every world pose this frame will be answered from, once.
void compose_snapshot(FrameSnapshot& snap, const Rig& rig) {
    snap.rig = rig;
    snap.localOrigin = g_localOrigin;
    snap.headWorld = rig.head;

    // Last line of defence on the optics. A zero-extent fov produces a degenerate
    // projection: xrLocateViews hands the mod nonsense and every capture comes
    // back black, which reads as a mod bug rather than a sim one. Repair and say
    // so, once, rather than silently rendering nothing.
    for (int e = 0; e < 2; ++e) {
        if (!fov_is_degenerate(snap.rig.fov[e])) continue;
        XRSIM_LOG_ONCE("xrsim: eye %d had a zero-extent fov - restoring the boot profile", e);
        Rig fresh;
        rig_defaults(fresh);
        snap.rig.fov[0] = fresh.fov[0];
        snap.rig.fov[1] = fresh.fov[1];
        break;
    }

    for (int h = 0; h < 2; ++h) {
        if (rig.handFollowsHead[h]) {
            // Parked relative to the head, so a hand stays in frame while the
            // agent sweeps the view. Orientation tracks the head, which makes
            // "point where I look" the default and keeps aim tests simple.
            Pose grip;
            grip.q = snap.headWorld.q;
            grip.p = v3_add(snap.headWorld.p, quat_rotate(snap.headWorld.q, rig.handOffset[h]));
            snap.gripWorld[h] = grip;
        } else {
            snap.gripWorld[h] = rig.grip[h];
        }

        // The aim pose runs along the pointing direction; the grip pose runs
        // along the controller handle. On Touch those differ by tens of degrees
        // (ENGINE_NOTES, M6), so the sim applies the same trim rather than
        // handing the mod two identical poses it could never tell apart.
        const Quat trim = quat_from_ypr(deg2rad(rig.aimTrimYaw[h]),
                                        deg2rad(rig.aimTrimPitch[h]), 0.0f);
        Pose aim = snap.gripWorld[h];
        aim.q = quat_norm(quat_mul(aim.q, trim));
        snap.aimWorld[h] = aim;
    }
}

} // namespace

FrameSnapshot snapshot() {
    std::lock_guard<std::mutex> lock(g_snapMutex);
    return g_snapshot;
}

void snapshot_copy(FrameSnapshot& out) {
    out = snapshot();
}

void snapshot_at(XrTime time, FrameSnapshot& out) {
    std::lock_guard<std::mutex> lock(g_snapMutex);
    for (size_t i = 0; i < g_historyCount; ++i) {
        const auto& frame = g_history[(g_historyNext + kSnapshotHistory - 1 - i) % kSnapshotHistory];
        if (frame.displayTime == time) { out = frame; return; }
    }
    out = g_snapshot;
}

// The single write of the rig, from the control channel's commit point.
void snapshot_set_rig(const Rig& rig) {
    std::lock_guard<std::mutex> lock(g_snapMutex);
    g_committedRig = rig;
    if (g_historyCount == 0) compose_snapshot(g_snapshot, g_committedRig);
}

void recenter_local_space() {
    std::lock_guard<std::mutex> lock(g_snapMutex);
    // Yaw and position only. Carrying pitch/roll into the origin would tilt the
    // whole world, which no runtime's recenter does.
    float yaw, pitch, roll;
    quat_to_ypr(g_snapshot.headWorld.q, yaw, pitch, roll);
    g_localOrigin.q = quat_from_ypr(yaw, 0.0f, 0.0f);
    g_localOrigin.p = g_snapshot.headWorld.p;
    XRSIM_LOG("xrsim: recentered LOCAL onto the head (yaw %.1f deg, y %.2f m)", rad2deg(yaw),
              g_localOrigin.p.y);

    XrEventDataBuffer buf{};
    auto* ev = reinterpret_cast<XrEventDataReferenceSpaceChangePending*>(&buf);
    ev->type = XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING;
    ev->referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    ev->changeTime = now_xr_time();
    ev->poseValid = XR_TRUE;
    ev->poseInPreviousSpace = to_xr(pose_identity());
    queue_event(buf);
}

void pacing_grant(uint32_t frames) {
    {
        std::lock_guard<std::mutex> lock(g_paceMutex);
        g.pacing.credits += frames;
    }
    g_paceCv.notify_all();
}

// Wake any waiter so it re-evaluates. This is for CONFIG changes (a new pace
// mode, a new refresh rate) and must NOT signal an error.
//
// Conflating the two produced a self-sustaining teardown loop: `pace step` set
// an abort flag, xrWaitFrame returned SESSION_LOST, the mod tore the session
// down, teardown called this again, and the next session died the same way at
// birth - forever. Waking and aborting are different things.
Pacing pacing_read() {
    std::lock_guard<std::mutex> lock(g_paceMutex);
    return g.pacing;
}

void pacing_configure(Pacing config) {
    {
        std::lock_guard<std::mutex> lock(g_paceMutex);
        if (config.mode != g.pacing.mode || config.hz != g.pacing.hz) g_nextDisplay = 0;
        config.credits = g.pacing.credits;
        g.pacing = config;
        ++g_paceRevision;
    }
    g_paceCv.notify_all();
}

// Abort an in-flight wait because the session is going away. Scoped to one
// session: cleared at create, so it can never leak into the next one.
void pacing_abort() {
    {
        std::lock_guard<std::mutex> lock(g_paceMutex);
        g_paceAbort = true;
        g_hasPendingFrame = false;
        g_gate.open.store(false);
    }
    g_paceCv.notify_all();
}

void pacing_reset_for_new_session() {
    std::scoped_lock lock(g_paceMutex, g_snapMutex);
    g_paceAbort = false;
    ++g_sessionEpoch;
    g_nextDisplay = 0;
    g_hasPendingFrame = false;
    g_gate.open.store(false);
    g_historyCount = 0;
    g_historyNext = 0;
}

// ---------------------------------------------------------------------------
// xrWaitFrame - the pacing core and the commit point
// ---------------------------------------------------------------------------

static XrResult impl_WaitFrame(XrSession session, const XrFrameWaitInfo*,
                               XrFrameState* state) noexcept {
    if (!session_valid(session)) return XR_ERROR_HANDLE_INVALID;
    if (!state) return XR_ERROR_VALIDATION_FAILURE;

    session_pump_state();
    if (!session_is_running()) return XR_ERROR_SESSION_NOT_RUNNING;

    if (g.hazards.waitFail > 0) {
        --g.hazards.waitFail;
        XRSIM_LOG("xrsim: hazard - xrWaitFrame returning SESSION_LOST on purpose");
        return XR_ERROR_SESSION_LOST;
    }

    std::unique_lock<std::mutex> paceLock(g_paceMutex);
    const uint64_t epoch = g_sessionEpoch;
    const auto stopped = [&] { return g_paceAbort || g_sessionEpoch != epoch; };
    // Keep one pending wait and one begun frame. A second wait blocks until
    // begin consumes the pending wait, independently of end. Bound the wait
    // when a broken client never begins the frame.
    if (!g_paceCv.wait_for(paceLock, std::chrono::seconds(1),
                          [&] { return !g_hasPendingFrame || stopped(); }))
        return XR_ERROR_RUNTIME_FAILURE;
    if (stopped()) return XR_ERROR_SESSION_LOST;

    // `idle on <ms>` stands in for a headset that has gone to sleep. Bounded by
    // idleMaxMs, because an unbounded stall on the present thread wedged this
    // project's game twice in the field and a test tool must not be able to
    // repeat that.
    if (g.pacing.idleBlockMs > 0) {
        const uint32_t ms = (g.pacing.idleBlockMs > g.pacing.idleMaxMs) ? g.pacing.idleMaxMs
                                                                       : g.pacing.idleBlockMs;
        g_paceCv.wait_for(paceLock, std::chrono::milliseconds(ms), stopped);
    }
    XrDuration period = 0;
    XrTime targetTime = 0;
    for (;;) {
        if (stopped()) return XR_ERROR_SESSION_LOST;
        period = period_ns();
        const auto revision = g_paceRevision;
        const auto changed = [&] { return stopped() || g_paceRevision != revision; };
        if (g.pacing.mode == PaceMode::Step) {
            if (g.pacing.credits == 0) {
                const uint32_t timeout = g.pacing.starveMs ? g.pacing.starveMs : kStepStarveMsDefault;
                const bool got = g_paceCv.wait_for(paceLock, std::chrono::milliseconds(timeout),
                                                   [&] { return g.pacing.credits > 0 || changed(); });
                if (changed()) continue;
                if (!got) {
                    if (!g.pacing.starveAdvance) return XR_ERROR_SESSION_LOST;
                    XRSIM_LOG("xrsim: STEP starved for %u ms - granting one frame "
                              "(step onstarve hold to disable)", timeout);
                    g.pacing.credits = 1;
                }
            }
            --g.pacing.credits;
        } else if (g.pacing.mode == PaceMode::Free) {
            const XrTime now = now_xr_time();
            const XrTime waitNs = g_nextDisplay - now;
            // Resync after a long pause or a clock anomaly.
            if (g_nextDisplay == 0 || waitNs < -10 * period || waitNs > 1000000000LL) {
                g_nextDisplay = now + period;
            } else {
                if (waitNs > 0 &&
                    g_paceCv.wait_for(paceLock, std::chrono::nanoseconds(waitNs), changed))
                    continue;
                g_nextDisplay += period;
            }
        }
        targetTime = g.pacing.mode == PaceMode::Free ? g_nextDisplay : now_xr_time() + period;
        break;
    }
    paceLock.unlock();

    // THE COMMIT POINT. Everything the agent staged since the last frame lands
    // here, atomically, so a multi-line command file (head pose + trigger + step)
    // is one instantaneous rig change that never tears across a frame.
    control_apply_pending();
    const auto sessionState = current_session_state();
    const bool shouldRender = session_should_render();
    paceLock.lock();
    if (stopped()) return XR_ERROR_SESSION_LOST;
    {
        std::lock_guard<std::mutex> lock(g_snapMutex);
        g_snapshot.index = ++g_frameIndex;
        g_snapshot.displayTime = (targetTime > g_snapshot.displayTime) ? targetTime
                                                                      : g_snapshot.displayTime + 1;
        g_snapshot.displayPeriod = period;
        g_snapshot.state = sessionState;
        compose_snapshot(g_snapshot, g_committedRig);
        g_history[g_historyNext] = g_snapshot;
        g_historyNext = (g_historyNext + 1) % kSnapshotHistory;
        if (g_historyCount < kSnapshotHistory) ++g_historyCount;
        g_pendingFrame = g_snapshot;
        g_hasPendingFrame = true;
        state->type = XR_TYPE_FRAME_STATE;
        state->predictedDisplayTime = g_snapshot.displayTime;
        state->predictedDisplayPeriod = period;
        // Session 54: `focus norender on` models VDXR's measured behaviour -
        // shouldRender held FALSE for the whole not-FOCUSED episode.
        state->shouldRender = shouldRender ? XR_TRUE : XR_FALSE;
    }

    g_gate.waited.fetch_add(1);
    paceLock.unlock();
    control_write_state();
    return XR_SUCCESS;
}

static XrResult impl_BeginFrame(XrSession session, const XrFrameBeginInfo*) noexcept {
    if (!session_valid(session)) return XR_ERROR_HANDLE_INVALID;
    if (!session_is_running()) return XR_ERROR_SESSION_NOT_RUNNING;
    if (g.hazards.beginFail > 0) {
        --g.hazards.beginFail;
        return XR_ERROR_SESSION_LOST;
    }
    bool discarded;
    {
        std::lock_guard<std::mutex> lock(g_paceMutex);
        if (g_paceAbort) return XR_ERROR_SESSION_LOST;
        if (!g_hasPendingFrame) return XR_ERROR_CALL_ORDER_INVALID;
        g_begunFrame = g_pendingFrame;
        g_hasPendingFrame = false;
        discarded = g_gate.open.exchange(true);
        g_gate.begun.fetch_add(1);
    }
    g_paceCv.notify_all();
    if (discarded) {
        g_gate.discarded.fetch_add(1);
        return XR_FRAME_DISCARDED;
    }
    return XR_SUCCESS;
}

// ---------------------------------------------------------------------------
// xrEndFrame - deep copy, then composite
// ---------------------------------------------------------------------------

static XrResult validate_subimage(const XrSwapchainSubImage& sub, bool depth = false) noexcept {
    const SimSwapchain* sc = swapchain_get(sub.swapchain);
    if (!sc || sub.imageArrayIndex >= sc->arraySize || !sc->everReleased || sc->depth != depth)
        return XR_ERROR_LAYER_INVALID;
    const auto& r = sub.imageRect;
    if (r.offset.x < 0 || r.offset.y < 0 || r.extent.width <= 0 || r.extent.height <= 0 ||
        int64_t(r.offset.x) + r.extent.width > sc->width ||
        int64_t(r.offset.y) + r.extent.height > sc->height)
        return XR_ERROR_SWAPCHAIN_RECT_INVALID;
    return XR_SUCCESS;
}

static XrResult impl_EndFrame(XrSession session, const XrFrameEndInfo* info) noexcept {
    if (!session_valid(session)) return XR_ERROR_HANDLE_INVALID;
    if (!info) return XR_ERROR_VALIDATION_FAILURE;
    if (!session_is_running()) return XR_ERROR_SESSION_NOT_RUNNING;
    if (g.hazards.endFail > 0) {
        --g.hazards.endFail;
        return XR_ERROR_SESSION_LOST;
    }
    FrameSnapshot begun;
    {
        std::lock_guard<std::mutex> lock(g_paceMutex);
        if (g_paceAbort) return XR_ERROR_SESSION_LOST;
        if (!g_gate.open.exchange(false)) {
            g_gate.outOfOrder.fetch_add(1);
            return XR_ERROR_CALL_ORDER_INVALID;
        }
        begun = g_begunFrame;
    }
    if (info->layerCount > kMaxLayers) return XR_ERROR_LAYER_LIMIT_EXCEEDED;
    if (info->layerCount && !info->layers) return XR_ERROR_VALIDATION_FAILURE;

    // Session 54: `focus throttle <ms>` - while the session is not FOCUSED the
    // runtime blocks xrEndFrame, exactly as VDXR was measured doing (~87 ms per
    // call at the raffle wedge). The block is inside the call, so an app that
    // runs its frame loop inline on the present thread is paced by it - the
    // game-freeze half of the wedge, reproducible on a desk.
    {
        const uint32_t throttleMs = g.focusThrottleMs;
        if (throttleMs > 0 && current_session_state() != XR_SESSION_STATE_FOCUSED)
            std::this_thread::sleep_for(std::chrono::milliseconds(throttleMs));
    }

    // The mod hands us pointers into its own STACK FRAME (openxr_runtime.cpp
    // builds `layers[]` as a local). Everything must be copied out before this
    // function returns; nothing app-owned may be read afterwards.
    SimSubmission sub;
    sub.frameIndex = g_gate.ended.load() + 1;
    sub.displayTime = info->displayTime;
    sub.blend = info->environmentBlendMode;
    sub.layerCount = 0;
    sub.snap = begun;

    for (uint32_t i = 0; i < info->layerCount; ++i) {
        const XrCompositionLayerBaseHeader* base = info->layers[i];
        if (!base) continue;
        SimLayer& dst = sub.layers[sub.layerCount];
        dst = SimLayer{};
        dst.type = base->type;
        dst.space = base->space;
        dst.flags = base->layerFlags;

        if (base->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            const auto* p = reinterpret_cast<const XrCompositionLayerProjection*>(base);
            if (p->viewCount != 2 || !p->views) return XR_ERROR_LAYER_INVALID;
            dst.viewCount = p->viewCount;
            uint32_t depthCount = 0;
            for (uint32_t v = 0; v < dst.viewCount; ++v) {
                const XrResult valid = validate_subimage(p->views[v].subImage);
                if (XR_FAILED(valid)) return valid;
                dst.views[v] = p->views[v];
                dst.views[v].next = nullptr;
                for (auto* chain = static_cast<const XrBaseInStructure*>(p->views[v].next);
                     chain; chain = chain->next) {
                    if (chain->type != XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR) continue;
                    const auto& d = *reinterpret_cast<const XrCompositionLayerDepthInfoKHR*>(chain);
                    if (!g.depthEnabled || dst.depth[v].type != XR_TYPE_UNKNOWN ||
                        !(d.minDepth >= 0 && d.maxDepth <= 1 && d.minDepth < d.maxDepth) ||
                        !(d.nearZ > 0 && d.farZ > 0 && d.nearZ != d.farZ))
                        return XR_ERROR_LAYER_INVALID;
                    const XrResult depthValid = validate_subimage(d.subImage, true);
                    if (XR_FAILED(depthValid)) return depthValid;
                    dst.depth[v] = d;
                    dst.depth[v].next = nullptr;
                    ++depthCount;
                }
            }
            if (depthCount != 0 && depthCount != dst.viewCount) return XR_ERROR_LAYER_INVALID;
        } else if (base->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            const auto* q = reinterpret_cast<const XrCompositionLayerQuad*>(base);
            const XrResult valid = validate_subimage(q->subImage);
            if (XR_FAILED(valid)) return valid;
            dst.eyeVisibility = q->eyeVisibility;
            dst.pose = q->pose;
            dst.size = q->size;
            dst.sub = q->subImage;
        } else {
            XRSIM_LOG_ONCE("xrsim: unsupported composition layer type %d - skipped",
                           static_cast<int>(base->type));
            continue;
        }
        ++sub.layerCount;
    }

    g_gate.ended.fetch_add(1);
    session_note_submitted_frame(sub.layerCount > 0);
    session_pump_state();

    // Decide whether this frame is a capture BEFORE compositing: the compositor
    // is off on ordinary frames (`compose oncapture`), so the steady-state cost
    // of having the sim attached is zero. This tool must never become the pacing
    // bug it was built to find.
    bool capture = false;
    uint32_t pending = g.captureCountdown.load();
    if (pending > 0) {
        capture = g.captureCountdown.compare_exchange_strong(pending, pending - 1);
    }
    const uint32_t every = g.captureEvery.load();
    if (!capture && every > 0 && (sub.frameIndex % every) == 0) capture = true;

    // The layer census is published EVERY frame, not only on capture frames, or
    // state.json reports whatever the last capture happened to see and an agent
    // polling "is the laser armed yet" reads a stale answer.
    compositor_note_layers(sub);
    if (capture || g.composeAlways.load()) compositor_on_end_frame(sub, capture);
    swapchains_begin_frame_census();
    return XR_SUCCESS;
}

// ---------------------------------------------------------------------------
// xrLocateViews
// ---------------------------------------------------------------------------

static XrResult impl_LocateViews(XrSession session, const XrViewLocateInfo* info,
                                 XrViewState* viewState, uint32_t capacity,
                                 uint32_t* countOutput, XrView* views) noexcept {
    if (!session_valid(session)) return XR_ERROR_HANDLE_INVALID;
    if (!info || !viewState || !countOutput) return XR_ERROR_VALIDATION_FAILURE;
    if (info->viewConfigurationType != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO)
        return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;

    *countOutput = 2;
    viewState->viewStateFlags = 0;
    if (capacity == 0) return XR_SUCCESS;
    if (capacity < 2 || !views) return XR_ERROR_SIZE_INSUFFICIENT;

    SimSpace* base = space_get(info->space);
    if (!base) return XR_ERROR_HANDLE_INVALID;

    FrameSnapshot snap;
    snapshot_at(info->displayTime, snap);

    Pose basePose;
    bool baseTracked = true;
    space_pose(*base, snap, basePose, baseTracked);
    const Pose baseInv = pose_inverse(basePose);

    for (uint32_t eye = 0; eye < 2; ++eye) {
        Pose offset = pose_identity();
        offset.p.x = (eye == 0 ? -0.5f : 0.5f) * snap.rig.ipdM;
        const Pose eyeWorld = pose_mul(snap.headWorld, offset);

        views[eye].type = XR_TYPE_VIEW;
        views[eye].next = nullptr;
        views[eye].pose = to_xr(pose_mul(baseInv, eyeWorld));
        views[eye].fov = to_xr(snap.rig.fov[eye]);
    }

    if (snap.rig.headValid) {
        viewState->viewStateFlags =
            XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT |
            XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT;
    }
    return XR_SUCCESS;
}

// ---------------------------------------------------------------------------
// Shims
// ---------------------------------------------------------------------------

XRAPI_ATTR XrResult XRAPI_CALL xrsim_WaitFrame(XrSession s, const XrFrameWaitInfo* i,
                                               XrFrameState* st) {
    XRSIM_ENTRY(impl_WaitFrame(s, i, st), "WaitFrame")
}
XRAPI_ATTR XrResult XRAPI_CALL xrsim_BeginFrame(XrSession s, const XrFrameBeginInfo* i) {
    XRSIM_ENTRY(impl_BeginFrame(s, i), "BeginFrame")
}
XRAPI_ATTR XrResult XRAPI_CALL xrsim_EndFrame(XrSession s, const XrFrameEndInfo* i) {
    XRSIM_ENTRY(impl_EndFrame(s, i), "EndFrame")
}
XRAPI_ATTR XrResult XRAPI_CALL xrsim_LocateViews(XrSession s, const XrViewLocateInfo* i,
                                                 XrViewState* vs, uint32_t c, uint32_t* o,
                                                 XrView* v) {
    XRSIM_ENTRY(impl_LocateViews(s, i, vs, c, o, v), "LocateViews")
}

} // namespace xrsim
