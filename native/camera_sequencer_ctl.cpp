#include "camera_sequencer_ctl.h"
#include "mini_json.h"

#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>

namespace uecap {

namespace {

struct ActivePeFrame {
    void* obj   = nullptr;
    void* uFn   = nullptr;
    void* parms = nullptr;
};

thread_local bool                       tl_inCamSeqDispatch = false;
thread_local std::vector<ActivePeFrame> tl_peActiveFrames;

struct ScopedCamSeqDispatchGuard {
    bool prev = false;
    ScopedCamSeqDispatchGuard() : prev(tl_inCamSeqDispatch) { tl_inCamSeqDispatch = true; }
    ~ScopedCamSeqDispatchGuard() { tl_inCamSeqDispatch = prev; }
};

constexpr double kPi       = 3.14159265358979323846;
constexpr double kDegToRad = kPi / 180.0;
constexpr double kRadToDeg = 180.0 / kPi;

std::string AsciiLowerStr(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::wstring Utf8ToWideStr(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) {
        std::wstring fallback;
        fallback.reserve(s.size());
        for (unsigned char c : s) fallback.push_back(static_cast<wchar_t>(c));
        return fallback;
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

std::string WideToUtf8Str(const std::wstring& w) {
    if (w.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

bool ContainsCaseInsensitiveW(const std::wstring& hay, const std::wstring& needle) {
    if (needle.empty()) return true;
    if (hay.size() < needle.size()) return false;
    auto lowerW = [](wchar_t c) -> wchar_t {
        return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
    };
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (lowerW(hay[i + j]) != lowerW(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

bool IsObjectLikePropertyClass(const std::wstring& cls) {
    return cls == L"ObjectProperty" || cls == L"ObjectPtrProperty";
}

void WriteScalarToAddr(void* dst, int32_t size, double val) {
    if (!dst) return;
    if (size == 8) {
        std::memcpy(dst, &val, sizeof(double));
    } else if (size == 4) {
        float f = static_cast<float>(val);
        std::memcpy(dst, &f, sizeof(float));
    }
}

bool ReadScalarFromAddr(const void* src, int32_t size, double& outVal) {
    if (!src) return false;
    if (size == 8) {
        double d = 0.0;
        std::memcpy(&d, src, sizeof(double));
        outVal = d;
        return true;
    }
    if (size == 4) {
        float f = 0.0f;
        std::memcpy(&f, src, sizeof(float));
        outVal = static_cast<double>(f);
        return true;
    }
    return false;
}

void WriteIntToAddr(void* dst, int32_t size, int64_t val) {
    if (!dst) return;
    if (size == 1) {
        uint8_t u = static_cast<uint8_t>(val);
        *static_cast<uint8_t*>(dst) = u;
    } else if (size == 2) {
        int16_t s = static_cast<int16_t>(val);
        std::memcpy(dst, &s, sizeof(s));
    } else if (size == 4) {
        int32_t v = static_cast<int32_t>(val);
        std::memcpy(dst, &v, sizeof(v));
    } else if (size == 8) {
        std::memcpy(dst, &val, sizeof(val));
    }
}

bool ReadIntFromAddr(const void* src, int32_t size, int64_t& outVal) {
    if (!src) return false;
    if (size == 1) {
        outVal = static_cast<int64_t>(*static_cast<const uint8_t*>(src));
        return true;
    }
    if (size == 2) {
        int16_t s = 0;
        std::memcpy(&s, src, sizeof(s));
        outVal = static_cast<int64_t>(s);
        return true;
    }
    if (size == 4) {
        int32_t v = 0;
        std::memcpy(&v, src, sizeof(v));
        outVal = static_cast<int64_t>(v);
        return true;
    }
    if (size == 8) {
        int64_t v = 0;
        std::memcpy(&v, src, sizeof(v));
        outVal = v;
        return true;
    }
    return false;
}

double NormalizeDeg(double deg) {
    double r = std::fmod(deg, 360.0);
    if (r >= 180.0) r -= 360.0;
    if (r < -180.0) r += 360.0;
    return r;
}

double LerpScalar(double a, double b, double t) {
    return a + (b - a) * t;
}

double LerpAngleDeg(double a, double b, double t) {
    double delta = NormalizeDeg(b - a);
    return a + delta * t;
}

double Clamp01(double t) {
    if (t <= 0.0) return 0.0;
    if (t >= 1.0) return 1.0;
    return t;
}

double ApplyEase(const char* name_unused, int kindIdx, double t) {
    (void)name_unused;
    t = Clamp01(t);
    switch (kindIdx) {
        case 1: return t * t;                                                       // InQuad
        case 2: return t * (2.0 - t);                                               // OutQuad
        case 3: return (t < 0.5) ? (2.0 * t * t) : (1.0 - std::pow(-2.0 * t + 2.0, 2.0) * 0.5); // InOutQuad
        case 4: return t * t * t;                                                   // InCubic
        case 5: return 1.0 - std::pow(1.0 - t, 3.0);                                // OutCubic
        case 6: return (t < 0.5) ? (4.0 * t * t * t) : (1.0 - std::pow(-2.0 * t + 2.0, 3.0) * 0.5); // InOutCubic
        case 7: return t * t * (3.0 - 2.0 * t);                                     // Smoothstep
        case 8: return t * t * t * (t * (t * 6.0 - 15.0) + 10.0);                    // Smootherstep
        default: return t;                                                          // Linear
    }
}

bool ParseEaseKind(const std::string& raw, int& outIdx) {
    std::string lc = AsciiLowerStr(raw);
    if (lc.empty() || lc == "linear") { outIdx = 0; return true; }
    if (lc == "in_quad" || lc == "ease_in_quad" || lc == "inquad") { outIdx = 1; return true; }
    if (lc == "out_quad" || lc == "ease_out_quad" || lc == "outquad") { outIdx = 2; return true; }
    if (lc == "in_out_quad" || lc == "ease_in_out_quad" || lc == "inoutquad") { outIdx = 3; return true; }
    if (lc == "in_cubic" || lc == "ease_in_cubic" || lc == "incubic") { outIdx = 4; return true; }
    if (lc == "out_cubic" || lc == "ease_out_cubic" || lc == "outcubic") { outIdx = 5; return true; }
    if (lc == "in_out_cubic" || lc == "ease_in_out_cubic" || lc == "inoutcubic") { outIdx = 6; return true; }
    if (lc == "smoothstep" || lc == "smooth") { outIdx = 7; return true; }
    if (lc == "smootherstep" || lc == "smoother") { outIdx = 8; return true; }
    return false;
}

template <typename VecT>
bool ParseVec3Json(const JsonVal* v, VecT& out) {
    if (!v) return false;
    if (v->type == JsonVal::Type::Object) {
        double n = 0.0;
        if (const auto* vx = v->Get("x"); vx && vx->AsNumber(n)) out.x = n;
        else if (const auto* vdx = v->Get("dx"); vdx && vdx->AsNumber(n)) out.x = n;
        if (const auto* vy = v->Get("y"); vy && vy->AsNumber(n)) out.y = n;
        else if (const auto* vdy = v->Get("dy"); vdy && vdy->AsNumber(n)) out.y = n;
        if (const auto* vz = v->Get("z"); vz && vz->AsNumber(n)) out.z = n;
        else if (const auto* vdz = v->Get("dz"); vdz && vdz->AsNumber(n)) out.z = n;
        return true;
    }
    if (v->type == JsonVal::Type::Array && v->arrVal.size() >= 3) {
        double x = 0.0, y = 0.0, z = 0.0;
        if (v->arrVal[0].AsNumber(x) && v->arrVal[1].AsNumber(y) && v->arrVal[2].AsNumber(z)) {
            out.x = x;
            out.y = y;
            out.z = z;
            return true;
        }
    }
    return false;
}

template <typename RotT>
bool ParseRot3Json(const JsonVal* v, RotT& out) {
    if (!v) return false;
    if (v->type == JsonVal::Type::Object) {
        double n = 0.0;
        if (const auto* vp = v->Get("pitch"); vp && vp->AsNumber(n)) out.pitch = n;
        if (const auto* vy = v->Get("yaw"); vy && vy->AsNumber(n)) out.yaw = n;
        if (const auto* vr = v->Get("roll"); vr && vr->AsNumber(n)) out.roll = n;
        return true;
    }
    if (v->type == JsonVal::Type::Array && v->arrVal.size() >= 3) {
        double p = 0.0, y = 0.0, r = 0.0;
        if (v->arrVal[0].AsNumber(p) && v->arrVal[1].AsNumber(y) && v->arrVal[2].AsNumber(r)) {
            out.pitch = p;
            out.yaw   = y;
            out.roll  = r;
            return true;
        }
    }
    return false;
}

} // namespace

CameraSequencerController::ScopedGtOpDepth::~ScopedGtOpDepth() {
    if (ctl.m_gtOpDepth > 0) --ctl.m_gtOpDepth;
    if (ctl.m_gtOpDepth == 0) {
        if (ctl.m_deferredExitRestorePending) {
            ctl.m_deferredExitRestorePending = false;
            ctl.m_unloadAbortCurrentGtOp     = false;
            ++ctl.m_gtOpDepth;
            ctl.RestoreScopeOnGt(UndoScope::Session, 0, true, true, false, 0);
            const uint64_t engSeq = ctl.m_hookHost ? ctl.m_hookHost->GetEngineGtActiveApplySeq() : 0;
            if (engSeq > 0) {
                ctl.RestoreScopeOnGt(UndoScope::Persistent, 0, true, true, false, engSeq + 1);
            }
            auto cont = std::move(ctl.m_deferredExitContinuation);
            ctl.m_deferredExitContinuation = nullptr;
            if (cont) cont();
            ctl.RestoreScopeOnGt(UndoScope::Persistent, 0, true, true, false, 0);
            ctl.SyncAtomicFlagsOnGt();
            --ctl.m_gtOpDepth;
        }
        if (ctl.m_detachAfterOuterExit) {
            ctl.m_detachAfterOuterExit = false;
            auto* owner = ctl.m_deferredDetachOwner;
            ctl.m_deferredDetachOwner = nullptr;
            ctl.OnReflectionDetaching(owner, false);
        }
    }
}

void CameraSequencerController::SetDeferredExitRestoreContinuation(std::function<void()> cb) {
    m_deferredExitContinuation = std::move(cb);
}

uint64_t CameraSequencerController::AllocateApplySeq() {
    if (m_hookHost) {
        const uint64_t extSeq = m_hookHost->AllocateCrossModuleApplySeq();
        if (extSeq > 0) return extSeq;
    }
    return m_localApplySeq.fetch_add(1, std::memory_order_acq_rel);
}

bool CameraSequencerController::HasActiveOrPendingSessionUndo(uint64_t sessionId) const {
    if (sessionId != 0 && HasPendingSession(sessionId)) return true;
    if (sessionId == 0 && m_pendingSessionCount.load(std::memory_order_acquire) > 0) return true;
    return m_liveSessionUndoCountAtomic.load(std::memory_order_acquire) > 0;
}

void CameraSequencerController::SyncAtomicFlagsOnGt() {
    const bool hasUndo = !m_undoStack.empty();
    const bool hasDef  = !m_deferredUndo.empty();
    uint32_t liveSession = 0;
    for (const auto& e : m_undoStack) {
        if (e.scope == UndoScope::Session) ++liveSession;
    }
    for (const auto& e : m_deferredUndo) {
        if (e.scope == UndoScope::Session) ++liveSession;
    }
    m_liveSessionUndoCountAtomic.store(liveSession, std::memory_order_release);
    m_hasDeferredUndoAtomic.store(hasDef, std::memory_order_release);
    m_hasPendingOrDeferredUndoAtomic.store(hasUndo || hasDef, std::memory_order_release);
}

void CameraSequencerController::FlushDeferredUndoOnGt() {
    if (m_deferredUndo.empty() || !m_refl) return;
    ScopedCamSeqDispatchGuard guard;
    for (size_t i = m_deferredUndo.size(); i > 0; --i) {
        const size_t idx = i - 1;
        void* obj = m_refl->ResolveWeak(m_deferredUndo[idx].target);
        const bool ok = RestoreSingleUndoEntryOnGt(m_deferredUndo[idx]);
        if (!m_refl->IsValidObject(obj) || ok) {
            m_deferredUndo.erase(m_deferredUndo.begin() + static_cast<ptrdiff_t>(idx));
        }
        if (ShouldAbortCurrentGtOp()) break;
    }
    SyncAtomicFlagsOnGt();
}

void CameraSequencerController::Attach(ICamSeqReflectionApi* refl, ICamSeqHookHost* hookHost) {
    std::lock_guard lock(m_queueMu);
    m_refl     = refl;
    m_hookHost = hookHost;
}

void CameraSequencerController::OnReflectionDetaching(ICamSeqReflectionApi* expectedOwner, bool insideCallback) {
    {
        std::lock_guard lock(m_queueMu);
        if (expectedOwner && m_refl != expectedOwner) return;
        for (auto& cmd : m_cmdQueue) {
            if (cmd.waiter) {
                std::lock_guard wlock(cmd.waiter->mu);
                cmd.waiter->ok       = false;
                cmd.waiter->respJson = R"({"ok":false,"error":"mod_unloading"})";
                cmd.waiter->done     = true;
                cmd.waiter->cv.notify_all();
            }
        }
        m_cmdQueue.clear();
        m_pendingSessions.clear();
        m_hasPendingCmds.store(false, std::memory_order_release);
        m_pendingSessionCount.store(0, std::memory_order_release);
    }

    if (m_gtOpDepth > 0) {
        m_detachAfterOuterExit = true;
        m_deferredDetachOwner  = expectedOwner;
        m_unloadAbortCurrentGtOp = true;
        return;
    }

    // Preserve any un-restored live undo items across hot-reload without calling ProcessEvent off-GT!
    for (auto& entry : m_undoStack) {
        m_deferredUndo.push_back(std::move(entry));
    }
    m_undoStack.clear();

    m_activeMask.store(0, std::memory_order_release);
    m_camArmed.store(false, std::memory_order_release);
    m_wantPeHooks.store(false, std::memory_order_release);
    m_persistentCam = CameraLayerState{};
    m_sessionCam    = CameraLayerState{};
    m_persistentSeqRules.clear();
    m_sessionSeqRules.clear();
    m_createdSeqMap.clear();
    m_lastRangeReadbacks.clear();
    m_readbacksDirty = true;
    m_sessionSeqId      = 0;
    m_cached            = CachedFns{};
    m_layouts           = StructLayoutCache{};
    m_lastObservedWorld = WeakObjectHandle{};
    m_localWorldGen     = 0;
    m_tickPc = {};
    m_nextPcProbeSec = 0.0;
    m_deferredExitContinuation = nullptr;
    SyncAtomicFlagsOnGt();
    if (!insideCallback && m_hookHost) {
        m_hookHost->NotifyCamSeqHooksIdleChanged();
    }

    {
        std::lock_guard lock(m_queueMu);
        if (!expectedOwner || m_refl == expectedOwner) {
            m_refl = nullptr;
        }
    }
    UpdatePublishedStatusSnapshot();
}

void CameraSequencerController::Detach(ICamSeqReflectionApi* expectedOwner) {
    OnReflectionDetaching(expectedOwner, false);
    std::lock_guard lock(m_queueMu);
    if (!expectedOwner || m_refl == nullptr) {
        m_hookHost = nullptr;
    }
}

void CameraSequencerController::ResetAllState() {
    {
        std::lock_guard lock(m_queueMu);
        for (auto& cmd : m_cmdQueue) {
            if (cmd.waiter) {
                std::lock_guard wlock(cmd.waiter->mu);
                cmd.waiter->ok       = false;
                cmd.waiter->respJson = R"({"ok":false,"error":"controller_reset"})";
                cmd.waiter->done     = true;
                cmd.waiter->cv.notify_all();
            }
        }
        m_cmdQueue.clear();
        m_pendingSessions.clear();
        m_hasPendingCmds.store(false, std::memory_order_release);
        m_pendingSessionCount.store(0, std::memory_order_release);
        m_executingGtCommands.store(false, std::memory_order_release);
    }
    m_undoStack.clear();
    m_deferredUndo.clear();
    m_createdSeqMap.clear();
    m_lastRangeReadbacks.clear();
    m_readbacksDirty = true;
    m_cached            = CachedFns{};
    m_layouts           = StructLayoutCache{};
    m_lastObservedWorld = WeakObjectHandle{};
    m_localWorldGen     = 0;
    m_tickPc = {};
    m_nextPcProbeSec = 0.0;
    m_persistentCam     = CameraLayerState{};
    m_sessionCam        = CameraLayerState{};
    m_persistentSeqRules.clear();
    m_sessionSeqRules.clear();
    m_sessionSeqId      = 0;
    m_liveSessionUndoCountAtomic.store(0, std::memory_order_release);
    m_lastError.clear();
    m_gtOpDepth                  = 0;
    m_unloadAbortCurrentGtOp     = false;
    m_deferredExitRestorePending = false;
    m_detachAfterOuterExit       = false;
    m_deferredDetachOwner        = nullptr;
    m_deferredExitContinuation   = nullptr;
    m_activeMask.store(0, std::memory_order_release);
    m_camArmed.store(false, std::memory_order_release);
    m_wantPeHooks.store(false, std::memory_order_release);
    SyncAtomicFlagsOnGt();
    UpdatePublishedStatusSnapshot();
}

bool CameraSequencerController::RequestOrRunUnloadRestoreOnGameThread() {
    if (m_gtOpDepth > 0) {
        m_deferredExitRestorePending = true;
        m_unloadAbortCurrentGtOp     = true;
        return false;
    }
    ScopedGtOpDepth depth(*this);
    const bool okS = RestoreScopeOnGt(UndoScope::Session, 0, true, true);
    const bool okP = RestoreScopeOnGt(UndoScope::Persistent, 0, true, true);
    SyncAtomicFlagsOnGt();
    return okS && okP && m_undoStack.empty() && m_deferredUndo.empty();
}

bool CameraSequencerController::ParseCameraSpec(const std::string& json, CameraSpec& outSpec, std::string& outErr) {
    outSpec = CameraSpec{};
    outErr.clear();
    if (json.empty()) return true;

    JsonVal root;
    MiniJsonParser parser(json);
    if (!parser.Parse(root) || root.type != JsonVal::Type::Object) {
        outErr = "camera_ctl must be a JSON object";
        return false;
    }

    std::string modeStr = "keep";
    if (const auto* v = root.Get("mode"); v && v->type == JsonVal::Type::String) {
        modeStr = AsciiLowerStr(v->strVal);
    }
    if (modeStr == "keep" || modeStr.empty()) outSpec.mode = CameraMode::Keep;
    else if (modeStr == "restore") outSpec.mode = CameraMode::Restore;
    else if (modeStr == "native_seq" || modeStr == "native") outSpec.mode = CameraMode::NativeSeq;
    else if (modeStr == "tripod") outSpec.mode = CameraMode::Tripod;
    else if (modeStr == "wide") outSpec.mode = CameraMode::Wide;
    else if (modeStr == "fixed") outSpec.mode = CameraMode::Fixed;
    else if (modeStr == "follow") outSpec.mode = CameraMode::Follow;
    else {
        outErr = "Unsupported camera_ctl.mode: " + modeStr;
        return false;
    }

    if (const auto* v = root.Get("trigger"); v && v->type == JsonVal::Type::String) {
        std::string ts = AsciiLowerStr(v->strVal);
        if (ts == "immediate" || ts.empty()) outSpec.trigger = TriggerSource::Immediate;
        else if (ts == "on_capture_start") outSpec.trigger = TriggerSource::OnCaptureStart;
        else if (ts == "on_new_level_sequence_play") outSpec.trigger = TriggerSource::OnNewLevelSequencePlay;
        else if (ts == "manual") outSpec.trigger = TriggerSource::Manual;
        else {
            outErr = "Unsupported camera_ctl.trigger: " + v->strVal;
            return false;
        }
    }

    if (const auto* v = root.Get("target_yaw_mode"); v && v->type == JsonVal::Type::String) {
        std::string ym = AsciiLowerStr(v->strVal);
        if (ym == "lock_initial") outSpec.yawMode = YawMode::LockInitial;
        else if (ym == "follow_actor") outSpec.yawMode = YawMode::FollowActor;
        else if (ym == "lock_on") outSpec.yawMode = YawMode::LockOn;
        else {
            outErr = "Unsupported camera_ctl.target_yaw_mode: " + v->strVal;
            return false;
        }
    }

    if (const auto* v = root.Get("relative_to_target"); v && v->type == JsonVal::Type::Bool) {
        outSpec.relativeToTarget = v->boolVal;
    }

    if (const auto* v = root.Get("location"); v) {
        if (!ParseVec3Json(v, outSpec.location)) {
            outErr = "Invalid camera_ctl.location";
            return false;
        }
        outSpec.hasLocation = true;
    }
    if (const auto* v = root.Get("offset"); v) {
        if (!ParseVec3Json(v, outSpec.offset)) {
            outErr = "Invalid camera_ctl.offset";
            return false;
        }
        outSpec.hasOffset = true;
    }
    if (const auto* v = root.Get("rotation"); v) {
        if (!ParseRot3Json(v, outSpec.rotation)) {
            outErr = "Invalid camera_ctl.rotation";
            return false;
        }
        outSpec.hasRotation = true;
    }
    if (const auto* v = root.Get("look_at_offset"); v) {
        if (!ParseVec3Json(v, outSpec.lookAtOffset)) {
            outErr = "Invalid camera_ctl.look_at_offset";
            return false;
        }
    }

    double num = 0.0;
    if (const auto* v = root.Get("dx"); v && v->AsNumber(num)) { outSpec.offset.x = num; outSpec.hasOffset = true; }
    if (const auto* v = root.Get("dy"); v && v->AsNumber(num)) { outSpec.offset.y = num; outSpec.hasOffset = true; }
    if (const auto* v = root.Get("dz"); v && v->AsNumber(num)) { outSpec.offset.z = num; outSpec.hasOffset = true; }

    if (const auto* v = root.Get("fov"); v && v->AsNumber(num)) {
        outSpec.hasFov = true;
        outSpec.fov    = std::clamp(num, 5.0, 170.0);
    }
    if (const auto* v = root.Get("aspect_ratio"); v && v->AsNumber(num)) {
        outSpec.hasAspectRatio = true;
        outSpec.aspectRatio    = std::clamp(num, 0.25, 8.0);
    }
    if (const auto* v = root.Get("constrain_aspect_ratio"); v && v->type == JsonVal::Type::Bool) {
        outSpec.hasConstrainAspect = true;
        outSpec.constrainAspect    = v->boolVal;
    }
    if (const auto* v = root.Get("smooth_hz"); v && v->AsNumber(num)) {
        outSpec.smoothHz = std::max(0.0, num);
    }

    if (const auto* v = root.Get("target_class"); v && v->type == JsonVal::Type::String) {
        outSpec.targetClass = Utf8ToWideStr(v->strVal);
    }
    if (const auto* v = root.Get("target_actor"); v && v->type == JsonVal::Type::String) {
        outSpec.targetActorName = Utf8ToWideStr(v->strVal);
    } else if (const auto* v2 = root.Get("target_actor_name"); v2 && v2->type == JsonVal::Type::String) {
        outSpec.targetActorName = Utf8ToWideStr(v2->strVal);
    }
    if (const auto* v = root.Get("socket"); v && v->type == JsonVal::Type::String) {
        outSpec.socketName = Utf8ToWideStr(v->strVal);
    } else if (const auto* v2 = root.Get("bone"); v2 && v2->type == JsonVal::Type::String) {
        outSpec.socketName = Utf8ToWideStr(v2->strVal);
    }
    if (const auto* v = root.Get("sequence_filter"); v && v->type == JsonVal::Type::String) {
        outSpec.sequenceFilter = v->strVal;
    }

    if (const auto* kfs = root.Get("keyframes"); kfs) {
        if (kfs->type != JsonVal::Type::Array) {
            outErr = "camera_ctl.keyframes must be an array";
            return false;
        }
        for (const auto& kv : kfs->arrVal) {
            if (kv.type != JsonVal::Type::Object) {
                outErr = "camera_ctl keyframe entry must be an object";
                return false;
            }
            CameraKeyframe kf{};
            if (const auto* tv = kv.Get("t"); tv && tv->AsNumber(num)) kf.tSec = std::max(0.0, num);
            else if (const auto* tsv = kv.Get("t_sec"); tsv && tsv->AsNumber(num)) kf.tSec = std::max(0.0, num);
            else if (const auto* ts2 = kv.Get("time_s"); ts2 && ts2->AsNumber(num)) kf.tSec = std::max(0.0, num);

            if (const auto* ov = kv.Get("offset"); ov && ParseVec3Json(ov, kf.offset)) kf.hasOffset = true;
            if (const auto* vdx = kv.Get("dx"); vdx && vdx->AsNumber(num)) { kf.offset.x = num; kf.hasOffset = true; }
            if (const auto* vdy = kv.Get("dy"); vdy && vdy->AsNumber(num)) { kf.offset.y = num; kf.hasOffset = true; }
            if (const auto* vdz = kv.Get("dz"); vdz && vdz->AsNumber(num)) { kf.offset.z = num; kf.hasOffset = true; }

            if (const auto* lv = kv.Get("location"); lv && ParseVec3Json(lv, kf.location)) kf.hasLocation = true;
            if (const auto* rv = kv.Get("rotation"); rv && ParseRot3Json(rv, kf.rotation)) kf.hasRotation = true;
            if (const auto* lp = kv.Get("pitch"); lp && lp->AsNumber(num)) { kf.rotation.pitch = num; kf.hasRotation = true; }
            if (const auto* ly = kv.Get("yaw"); ly && ly->AsNumber(num)) { kf.rotation.yaw = num; kf.hasRotation = true; }
            if (const auto* lr = kv.Get("roll"); lr && lr->AsNumber(num)) { kf.rotation.roll = num; kf.hasRotation = true; }
            if (const auto* lkv = kv.Get("look_at_offset"); lkv && ParseVec3Json(lkv, kf.lookAtOffset)) kf.hasLookOffset = true;
            if (const auto* fv = kv.Get("fov"); fv && fv->AsNumber(num)) {
                kf.hasFov = true;
                kf.fov    = std::clamp(num, 5.0, 170.0);
            }
            if (const auto* ev = kv.Get("ease"); ev && ev->type == JsonVal::Type::String) {
                int easeIdx = 0;
                if (!ParseEaseKind(ev->strVal, easeIdx)) {
                    outErr = "Unsupported keyframe ease: " + ev->strVal;
                    return false;
                }
                kf.ease = static_cast<EaseKind>(easeIdx);
            }
            outSpec.keyframes.push_back(kf);
        }
        std::stable_sort(outSpec.keyframes.begin(), outSpec.keyframes.end(),
                         [](const CameraKeyframe& a, const CameraKeyframe& b) { return a.tSec < b.tSec; });
    }
    return true;
}

bool CameraSequencerController::ParseSeqRangesSpec(const std::string& json, std::vector<SeqRangeRule>& outRules, std::string& outErr) {
    outRules.clear();
    outErr.clear();
    if (json.empty()) return true;

    JsonVal root;
    MiniJsonParser parser(json);
    if (!parser.Parse(root)) {
        outErr = "sequence_playback_ranges must be valid JSON";
        return false;
    }

    const JsonVal* arr = nullptr;
    std::vector<JsonVal> singleWrap;
    if (root.type == JsonVal::Type::Array) {
        arr = &root;
    } else if (root.type == JsonVal::Type::Object) {
        if (const auto* r = root.Get("ranges"); r && r->type == JsonVal::Type::Array) {
            arr = r;
        } else if (const auto* r2 = root.Get("rules"); r2 && r2->type == JsonVal::Type::Array) {
            arr = r2;
        } else if (root.Get("start_frame") || root.Get("duration_frames") || root.Get("end_frame")) {
            singleWrap.push_back(root);
        } else {
            outErr = "sequence_ctl JSON requires `ranges` array or `start_frame`/`duration_frames`";
            return false;
        }
    } else {
        outErr = "sequence_playback_ranges must be a JSON array or object";
        return false;
    }

    const auto& items = arr ? arr->arrVal : singleWrap;
    for (const auto& item : items) {
        if (item.type != JsonVal::Type::Object) {
            outErr = "Each sequence playback range rule must be an object";
            return false;
        }
        SeqRangeRule rule{};
        if (const auto* fv = item.Get("sequence"); fv && fv->type == JsonVal::Type::String) rule.filter = fv->strVal;
        else if (const auto* af = item.Get("actor_name"); af && af->type == JsonVal::Type::String) rule.filter = af->strVal;
        else if (const auto* nf = item.Get("asset_name"); nf && nf->type == JsonVal::Type::String) rule.filter = nf->strVal;
        else if (const auto* fl = item.Get("filter"); fl && fl->type == JsonVal::Type::String) rule.filter = fl->strVal;

        double sf = 0.0, df = -1.0, ef = -1.0;
        bool hasSf = false, hasDf = false, hasEf = false;
        if (const auto* v = item.Get("start_frame"); v && v->AsNumber(sf)) { hasSf = true; }
        if (const auto* v = item.Get("duration_frames"); v && v->AsNumber(df)) { hasDf = true; }
        if (const auto* v = item.Get("end_frame"); v && v->AsNumber(ef)) { hasEf = true; }
        if (!hasSf) {
            outErr = "Sequence range rule missing start_frame";
            return false;
        }
        constexpr double kMinInt32D = -2147483648.0;
        constexpr double kMaxInt32D = 2147483647.0;
        if (!std::isfinite(sf) || sf < kMinInt32D || sf > kMaxInt32D) {
            outErr = "Sequence range start_frame out of int32 bounds";
            return false;
        }
        const int64_t sf64 = std::llround(sf);
        int64_t dur64 = 0;
        if (hasDf) {
            if (!std::isfinite(df) || df < 1.0 || df > kMaxInt32D) {
                outErr = "Sequence range duration_frames out of int32 positive bounds";
                return false;
            }
            dur64 = std::llround(df);
        } else if (hasEf) {
            if (!std::isfinite(ef) || ef < kMinInt32D || ef > kMaxInt32D) {
                outErr = "Sequence range end_frame out of int32 bounds";
                return false;
            }
            const int64_t ef64 = std::llround(ef);
            dur64 = ef64 - sf64;
        } else {
            outErr = "Sequence range rule requires duration_frames or end_frame";
            return false;
        }
        if (dur64 <= 0 || dur64 > INT32_MAX || (sf64 + dur64) > INT32_MAX || (sf64 + dur64) < INT32_MIN) {
            outErr = "Sequence range start+duration out of valid int32 bounds";
            return false;
        }
        rule.startFrame     = static_cast<int32_t>(sf64);
        rule.durationFrames = static_cast<int32_t>(dur64);
        if (const auto* v = item.Get("play"); v && v->type == JsonVal::Type::Bool) rule.startPlayback = v->boolVal;
        if (const auto* v = item.Get("on_new_play"); v && v->type == JsonVal::Type::Bool) rule.onNewPlay = v->boolVal;
        outRules.push_back(std::move(rule));
    }
    return true;
}

bool CameraSequencerController::ValidateSessionConfigsJson(
    const std::string& cameraCtlJson,
    const std::string& seqRangesJson,
    std::string&       outErr)
{
    CameraSpec cam{};
    if (!cameraCtlJson.empty() && !ParseCameraSpec(cameraCtlJson, cam, outErr)) {
        return false;
    }
    std::vector<SeqRangeRule> rules;
    if (!seqRangesJson.empty() && !ParseSeqRangesSpec(seqRangesJson, rules, outErr)) {
        return false;
    }
    outErr.clear();
    return true;
}

void CameraSequencerController::ArmPendingSession(uint64_t sessionId, const std::string& cameraCtlJson, const std::string& seqRangesJson) {
    std::lock_guard lock(m_queueMu);
    m_pendingSessions.erase(
        std::remove_if(m_pendingSessions.begin(), m_pendingSessions.end(),
                       [sessionId](const PendingSessionCfg& p) { return p.sessionId == sessionId; }),
        m_pendingSessions.end());
    m_pendingSessions.push_back(PendingSessionCfg{ sessionId, cameraCtlJson, seqRangesJson });
    m_pendingSessionCount.store(static_cast<uint32_t>(m_pendingSessions.size()), std::memory_order_release);
}

void CameraSequencerController::CancelPendingSession(uint64_t sessionId) {
    std::lock_guard lock(m_queueMu);
    m_pendingSessions.erase(
        std::remove_if(m_pendingSessions.begin(), m_pendingSessions.end(),
                       [sessionId](const PendingSessionCfg& p) { return p.sessionId == sessionId; }),
        m_pendingSessions.end());
    m_pendingSessionCount.store(static_cast<uint32_t>(m_pendingSessions.size()), std::memory_order_release);
}

bool CameraSequencerController::HasPendingSession(uint64_t sessionId) const {
    std::lock_guard lock(m_queueMu);
    return std::any_of(m_pendingSessions.begin(), m_pendingSessions.end(),
                       [sessionId](const PendingSessionCfg& p) { return p.sessionId == sessionId; });
}

void CameraSequencerController::RefreshCachesOnGt(uint64_t worldGen, bool camera, bool ranges) {
    if (!m_refl) return;
    if (worldGen == 0) worldGen = 1;
    if (m_cached.worldGen != worldGen || m_layouts.worldGen != worldGen) {
        m_cached = CachedFns{};
        m_layouts = StructLayoutCache{};
        m_cached.worldGen = m_layouts.worldGen = worldGen;
        // Both anti-cut and range handling inspect player lifecycle and Play events.
        LoadSharedCacheOnGt();
    }
    if (camera && !m_cached.cameraReady) {
        LoadCameraCacheOnGt();
        m_cached.cameraReady = true;
    }
    if (ranges && !m_cached.rangesReady) {
        LoadRangeCacheOnGt();
        m_cached.rangesReady = true;
    }
}

void CameraSequencerController::LoadCameraCacheOnGt() {
    // 1. Resolve UScriptStruct field layouts dynamically (handles UE4 float 12B vs UE5 double 24B seamlessly).
    // Strictly require ALL constituent fields before marking any struct layout valid — zero unverified offset fallbacks!
    RawStructInfo info{};
    if (m_refl->InspectStructLayout(L"/Script/CoreUObject.Vector", info)) {
        bool anyDouble = false;
        bool hasX = false, hasY = false, hasZ = false;
        int32_t maxEnd = 0;
        for (const auto& f : info.fields) {
            maxEnd = std::max(maxEnd, f.offset + f.size);
            if (f.className == L"DoubleProperty" || f.size == 8) anyDouble = true;
            if (f.name == L"X") { m_layouts.vec.offX = f.offset; hasX = true; }
            else if (f.name == L"Y") { m_layouts.vec.offY = f.offset; hasY = true; }
            else if (f.name == L"Z") { m_layouts.vec.offZ = f.offset; hasZ = true; }
        }
        m_layouts.vec.isDouble  = anyDouble;
        m_layouts.vec.totalSize = std::max(maxEnd, anyDouble ? 24 : 12);
        m_layouts.vec.valid     = hasX && hasY && hasZ;
    }

    info = RawStructInfo{};
    if (m_refl->InspectStructLayout(L"/Script/CoreUObject.Rotator", info)) {
        bool anyDouble = false;
        bool hasP = false, hasY = false, hasR = false;
        int32_t maxEnd = 0;
        for (const auto& f : info.fields) {
            maxEnd = std::max(maxEnd, f.offset + f.size);
            if (f.className == L"DoubleProperty" || f.size == 8) anyDouble = true;
            if (f.name == L"Pitch") { m_layouts.rot.offPitch = f.offset; hasP = true; }
            else if (f.name == L"Yaw") { m_layouts.rot.offYaw = f.offset; hasY = true; }
            else if (f.name == L"Roll") { m_layouts.rot.offRoll = f.offset; hasR = true; }
        }
        m_layouts.rot.isDouble  = anyDouble;
        m_layouts.rot.totalSize = std::max(maxEnd, anyDouble ? 24 : 12);
        m_layouts.rot.valid     = hasP && hasY && hasR;
    }

    info = RawStructInfo{};
    if (m_refl->InspectStructLayout(L"/Script/CoreUObject.Quat", info)) {
        bool anyDouble = false;
        bool hasX = false, hasY = false, hasZ = false, hasW = false;
        int32_t maxEnd = 0;
        for (const auto& f : info.fields) {
            maxEnd = std::max(maxEnd, f.offset + f.size);
            if (f.className == L"DoubleProperty" || f.size == 8) anyDouble = true;
            if (f.name == L"X") { m_layouts.quat.offX = f.offset; hasX = true; }
            else if (f.name == L"Y") { m_layouts.quat.offY = f.offset; hasY = true; }
            else if (f.name == L"Z") { m_layouts.quat.offZ = f.offset; hasZ = true; }
            else if (f.name == L"W") { m_layouts.quat.offW = f.offset; hasW = true; }
        }
        m_layouts.quat.isDouble  = anyDouble;
        m_layouts.quat.totalSize = std::max(maxEnd, anyDouble ? 32 : 16);
        m_layouts.quat.valid     = hasX && hasY && hasZ && hasW;
    }

    info = RawStructInfo{};
    if (m_refl->InspectStructLayout(L"/Script/CoreUObject.Transform", info)) {
        bool hasRot = false, hasTrans = false, hasScale = false;
        int32_t maxEnd = 0;
        for (const auto& f : info.fields) {
            maxEnd = std::max(maxEnd, f.offset + f.size);
            if (f.name == L"Rotation") { m_layouts.transform.offRot = f.offset; hasRot = true; }
            else if (f.name == L"Translation") { m_layouts.transform.offTrans = f.offset; hasTrans = true; }
            else if (f.name == L"Scale3D") { m_layouts.transform.offScale = f.offset; hasScale = true; }
        }
        m_layouts.transform.totalSize = std::max(maxEnd, m_layouts.vec.isDouble ? 96 : 48);
        m_layouts.transform.valid     = hasRot && hasTrans && hasScale && m_layouts.quat.valid && m_layouts.vec.valid;
    }

    m_cached.fnSeqSetDisableCameraCuts       = m_refl->StaticFindObject(L"/Script/MovieScene.MovieSceneSequencePlayer:SetDisableCameraCuts");
    m_cached.fnSetViewTargetWithBlend        = m_refl->StaticFindObject(L"/Script/Engine.PlayerController:SetViewTargetWithBlend");
    m_cached.fnGetViewTarget                 = m_refl->StaticFindObject(L"/Script/Engine.PlayerController:GetViewTarget");
    m_cached.fnBeginDeferredActorSpawn       = m_refl->StaticFindObject(L"/Script/Engine.GameplayStatics:BeginDeferredActorSpawnFromClass");
    m_cached.fnFinishSpawningActor           = m_refl->StaticFindObject(L"/Script/Engine.GameplayStatics:FinishSpawningActor");
    m_cached.fnK2SetActorLocationAndRotation = m_refl->StaticFindObject(L"/Script/Engine.Actor:K2_SetActorLocationAndRotation");
    m_cached.fnK2GetActorLocation            = m_refl->StaticFindObject(L"/Script/Engine.Actor:K2_GetActorLocation");
    m_cached.fnK2GetActorRotation            = m_refl->StaticFindObject(L"/Script/Engine.Actor:K2_GetActorRotation");
    m_cached.fnK2DestroyActor                = m_refl->StaticFindObject(L"/Script/Engine.Actor:K2_DestroyActor");
    m_cached.fnGetCameraComponent            = m_refl->StaticFindObject(L"/Script/Engine.CameraActor:GetCameraComponent");
    m_cached.fnSetFieldOfView                = m_refl->StaticFindObject(L"/Script/Engine.CameraComponent:SetFieldOfView");
    m_cached.fnDoesSocketExist               = m_refl->StaticFindObject(L"/Script/Engine.SceneComponent:DoesSocketExist");
    m_cached.fnGetSocketLocation             = m_refl->StaticFindObject(L"/Script/Engine.SceneComponent:GetSocketLocation");

    // Inspect SetViewTargetWithBlend parm offsets for fast Pre hook rewrite
    if (m_cached.fnSetViewTargetWithBlend) {
        uint16_t psz = 0;
        std::vector<ReflFieldDesc> parms;
        if (m_refl->InspectFunctionParams(m_cached.fnSetViewTargetWithBlend, psz, parms)) {
            for (const auto& p : parms) {
                if (p.name == L"NewViewTarget" || (IsObjectLikePropertyClass(p.className) && m_cached.offVtNewViewTarget < 0)) {
                    m_cached.offVtNewViewTarget  = p.offset;
                    m_cached.propVtNewViewTarget = p.prop;
                } else if (p.name == L"BlendTime") {
                    m_cached.offVtBlendTime  = p.offset;
                    m_cached.sizeVtBlendTime = p.size;
                } else if (p.name == L"BlendFunc") {
                    m_cached.offVtBlendFunc  = p.offset;
                    m_cached.sizeVtBlendFunc = p.size;
                } else if (p.name == L"BlendExp") {
                    m_cached.offVtBlendExp  = p.offset;
                    m_cached.sizeVtBlendExp = p.size;
                } else if ((p.name == L"bLockOutgoing" || p.name == L"LockOutgoing") && p.className == L"BoolProperty") {
                    m_cached.propVtLockOutgoing = p.prop;
                }
            }
        }
    }
    if (m_cached.fnSeqSetDisableCameraCuts) {
        uint16_t psz = 0;
        std::vector<ReflFieldDesc> parms;
        if (m_refl->InspectFunctionParams(m_cached.fnSeqSetDisableCameraCuts, psz, parms)) {
            for (const auto& p : parms) {
                if (p.className == L"BoolProperty") {
                    m_cached.propDisableCutsBool = p.prop;
                    break;
                }
            }
        }
    }
}

void CameraSequencerController::LoadSharedCacheOnGt() {
    RawStructInfo info{};
    if (m_refl->InspectStructLayout(L"/Script/CoreUObject.FrameNumber", info)) {
        bool hasVal = false;
        for (const auto& f : info.fields) {
            if (f.name == L"Value") {
                m_layouts.fnNumOffValue = f.offset;
                m_layouts.fnNumSize     = f.size;
                hasVal                  = (f.size == 4);
            }
        }
        m_layouts.hasFrameNumber = hasVal;
    }
    info = RawStructInfo{};
    if (m_refl->InspectStructLayout(L"/Script/CoreUObject.FrameTime", info)) {
        bool hasFn = false, hasSub = false;
        int32_t maxEnd = 8;
        for (const auto& f : info.fields) {
            maxEnd = std::max(maxEnd, f.offset + f.size);
            if (f.name == L"FrameNumber") { m_layouts.ftOffFrameNumber = f.offset; hasFn = true; }
            else if (f.name == L"SubFrame") { m_layouts.ftOffSubFrame = f.offset; hasSub = (f.size == 4); }
        }
        m_layouts.ftSize       = maxEnd;
        m_layouts.hasFrameTime = hasFn && hasSub;
    }
    info = RawStructInfo{};
    if (m_refl->InspectStructLayout(L"/Script/CoreUObject.QualifiedFrameTime", info)) {
        bool hasTime = false;
        int32_t maxEnd = 16;
        for (const auto& f : info.fields) {
            maxEnd = std::max(maxEnd, f.offset + f.size);
            if (f.name == L"Time") { m_layouts.qftOffTime = f.offset; hasTime = true; }
            else if (f.name == L"Rate") m_layouts.qftOffRate = f.offset;
        }
        m_layouts.qftSize               = maxEnd;
        m_layouts.hasQualifiedFrameTime = hasTime;
    }

    // 2. Cache UFunction* pointers for O(1) pointer matching inside ProcessEvent hooks.
    m_cached.fnCreateLevelSequencePlayer     = m_refl->StaticFindObject(L"/Script/LevelSequence.LevelSequencePlayer:CreateLevelSequencePlayer");
    m_cached.fnSeqPlay                       = m_refl->StaticFindObject(L"/Script/MovieScene.MovieSceneSequencePlayer:Play");
    m_cached.fnSeqPlayLooping                = m_refl->StaticFindObject(L"/Script/MovieScene.MovieSceneSequencePlayer:PlayLooping");
    m_cached.fnSeqPlayTo                     = m_refl->StaticFindObject(L"/Script/MovieScene.MovieSceneSequencePlayer:PlayTo");
    m_cached.fnSeqGetStartTime               = m_refl->StaticFindObject(L"/Script/MovieScene.MovieSceneSequencePlayer:GetStartTime");
    m_cached.fnSeqGetEndTime                 = m_refl->StaticFindObject(L"/Script/MovieScene.MovieSceneSequencePlayer:GetEndTime");
    m_cached.fnSeqGetSequence                = m_refl->StaticFindObject(L"/Script/MovieScene.MovieSceneSequencePlayer:GetSequence");
    if (m_cached.fnCreateLevelSequencePlayer) {
        uint16_t psz = 0;
        std::vector<ReflFieldDesc> parms;
        if (m_refl->InspectFunctionParams(m_cached.fnCreateLevelSequencePlayer, psz, parms)) {
            for (const auto& p : parms) {
                if ((p.flags & 0x0000000000000400ULL) && IsObjectLikePropertyClass(p.className)) {
                    m_cached.propCreateSeqRet = p.prop;
                    m_cached.offCreateSeqRet  = p.offset;
                } else if ((p.name == L"InLevelSequence" || p.name == L"LevelSequence") &&
                           IsObjectLikePropertyClass(p.className)) {
                    m_cached.propCreateSeqAsset = p.prop;
                    m_cached.offCreateSeqAsset  = p.offset;
                }
            }
        }
    }
    if (m_cached.fnSeqGetSequence) {
        uint16_t psz = 0;
        std::vector<ReflFieldDesc> parms;
        if (m_refl->InspectFunctionParams(m_cached.fnSeqGetSequence, psz, parms)) {
            m_cached.seqGetSequenceParmsSize = psz;
            for (const auto& p : parms) {
                if ((p.flags & 0x0000000000000400ULL) && IsObjectLikePropertyClass(p.className)) {
                    m_cached.propSeqGetSequenceRet = p.prop;
                    m_cached.offSeqGetSequenceRet  = p.offset;
                    break;
                }
            }
        }
    }
}

void CameraSequencerController::LoadRangeCacheOnGt() {
    RawStructInfo info{};
    if (m_refl->InspectStructLayout(L"/Script/MovieScene.MovieSceneSequencePlaybackParams", info)) {
        bool hasFrame = false;
        int32_t maxEnd = 24;
        for (const auto& f : info.fields) {
            maxEnd = std::max(maxEnd, f.offset + f.size);
            if (f.name == L"Frame") { m_layouts.ppOffFrame = f.offset; hasFrame = true; }
            else if (f.name == L"PositionType") {
                m_layouts.ppHasPosType  = true;
                m_layouts.ppOffPosType  = f.offset;
                m_layouts.ppSizePosType = f.size;
            } else if (f.name == L"UpdateMethod") {
                m_layouts.ppHasUpdateMethod  = true;
                m_layouts.ppOffUpdateMethod  = f.offset;
                m_layouts.ppSizeUpdateMethod = f.size;
            } else if (f.name == L"bHasJumped") {
                m_layouts.ppHasHasJumped  = true;
                m_layouts.ppHasJumpedProp = f.prop;
            }
        }
        m_layouts.ppSize            = maxEnd;
        m_layouts.hasPlaybackParams = hasFrame;
    }
    m_cached.fnSeqSetFrameRange              = m_refl->StaticFindObject(L"/Script/MovieScene.MovieSceneSequencePlayer:SetFrameRange");
    m_cached.fnSeqGetCurrentTime             = m_refl->StaticFindObject(L"/Script/MovieScene.MovieSceneSequencePlayer:GetCurrentTime");
    m_cached.fnSeqSetPlaybackPosition        = m_refl->StaticFindObject(L"/Script/MovieScene.MovieSceneSequencePlayer:SetPlaybackPosition");
    if (m_cached.fnSeqSetFrameRange) {
        uint16_t psz = 0;
        std::vector<ReflFieldDesc> parms;
        if (m_refl->InspectFunctionParams(m_cached.fnSeqSetFrameRange, psz, parms)) {
            m_cached.setRangeParmsSize = psz;
            int nonRetIdx = 0;
            for (const auto& p : parms) {
                if (p.flags & 0x0000000000000400ULL) continue;
                if (p.name == L"StartFrame" || (nonRetIdx == 0 && m_cached.offSetRangeStart < 0)) {
                    m_cached.offSetRangeStart = p.offset;
                } else if (p.name == L"Duration" || (nonRetIdx == 1 && m_cached.offSetRangeDuration < 0)) {
                    m_cached.offSetRangeDuration = p.offset;
                } else if (p.name == L"SubFrames" || (nonRetIdx == 2 && m_cached.offSetRangeSubFrames < 0)) {
                    m_cached.offSetRangeSubFrames = p.offset;
                }
                ++nonRetIdx;
            }
            m_cached.setRangeArgCount = nonRetIdx;
        }
    }
}

bool CameraSequencerController::WriteVec3Raw(void* dst, const Vec3& v) const {
    if (!dst || !m_layouts.vec.valid) return false;
    auto* base = static_cast<uint8_t*>(dst);
    const int32_t elemSz = m_layouts.vec.isDouble ? 8 : 4;
    WriteScalarToAddr(base + m_layouts.vec.offX, elemSz, v.x);
    WriteScalarToAddr(base + m_layouts.vec.offY, elemSz, v.y);
    WriteScalarToAddr(base + m_layouts.vec.offZ, elemSz, v.z);
    return true;
}

bool CameraSequencerController::ReadVec3Raw(const void* src, Vec3& outV) const {
    if (!src || !m_layouts.vec.valid) return false;
    const auto* base = static_cast<const uint8_t*>(src);
    const int32_t elemSz = m_layouts.vec.isDouble ? 8 : 4;
    return ReadScalarFromAddr(base + m_layouts.vec.offX, elemSz, outV.x) &&
           ReadScalarFromAddr(base + m_layouts.vec.offY, elemSz, outV.y) &&
           ReadScalarFromAddr(base + m_layouts.vec.offZ, elemSz, outV.z);
}

bool CameraSequencerController::WriteRot3Raw(void* dst, const Rot3& r) const {
    if (!dst || !m_layouts.rot.valid) return false;
    auto* base = static_cast<uint8_t*>(dst);
    const int32_t elemSz = m_layouts.rot.isDouble ? 8 : 4;
    WriteScalarToAddr(base + m_layouts.rot.offPitch, elemSz, r.pitch);
    WriteScalarToAddr(base + m_layouts.rot.offYaw, elemSz, r.yaw);
    WriteScalarToAddr(base + m_layouts.rot.offRoll, elemSz, r.roll);
    return true;
}

bool CameraSequencerController::ReadRot3Raw(const void* src, Rot3& outR) const {
    if (!src || !m_layouts.rot.valid) return false;
    const auto* base = static_cast<const uint8_t*>(src);
    const int32_t elemSz = m_layouts.rot.isDouble ? 8 : 4;
    return ReadScalarFromAddr(base + m_layouts.rot.offPitch, elemSz, outR.pitch) &&
           ReadScalarFromAddr(base + m_layouts.rot.offYaw, elemSz, outR.yaw) &&
           ReadScalarFromAddr(base + m_layouts.rot.offRoll, elemSz, outR.roll);
}

bool CameraSequencerController::WriteTransformRaw(void* dst, const Vec3& loc, const Rot3& rot) const {
    if (!dst || !m_layouts.transform.valid || !m_layouts.quat.valid || !m_layouts.vec.valid) return false;
    auto* base = static_cast<uint8_t*>(dst);
    const double half = kDegToRad * 0.5;
    const double sp = std::sin(rot.pitch * half), cp = std::cos(rot.pitch * half);
    const double sy = std::sin(rot.yaw * half), cy = std::cos(rot.yaw * half);
    const double sr = std::sin(rot.roll * half), cr = std::cos(rot.roll * half);

    const double qx = cr * sp * sy - sr * cp * cy;
    const double qy = -cr * sp * cy - sr * cp * sy;
    const double qz = cr * cp * sy - sr * sp * cy;
    const double qw = cr * cp * cy + sr * sp * sy;

    const int32_t qSz = m_layouts.quat.isDouble ? 8 : 4;
    auto* qBase = base + m_layouts.transform.offRot;
    WriteScalarToAddr(qBase + m_layouts.quat.offX, qSz, qx);
    WriteScalarToAddr(qBase + m_layouts.quat.offY, qSz, qy);
    WriteScalarToAddr(qBase + m_layouts.quat.offZ, qSz, qz);
    WriteScalarToAddr(qBase + m_layouts.quat.offW, qSz, qw);

    return WriteVec3Raw(base + m_layouts.transform.offTrans, loc) &&
           WriteVec3Raw(base + m_layouts.transform.offScale, Vec3{ 1.0, 1.0, 1.0 });
}

void* CameraSequencerController::SpawnCameraActorOnGt(void* worldCtx, const Vec3& loc, const Rot3& rot) {
    if (!m_refl || !m_refl->IsValidObject(worldCtx) || !m_layouts.transform.valid) return nullptr;
    void* gps     = m_refl->ResolveGameplayStaticsCdo();
    void* camCls  = m_refl->StaticFindObject(L"/Script/Engine.CameraActor");
    void* fnBegin = m_cached.fnBeginDeferredActorSpawn ? m_cached.fnBeginDeferredActorSpawn
                                                       : (gps ? m_refl->FindFunctionByName(gps, L"BeginDeferredActorSpawnFromClass") : nullptr);
    void* fnFin   = m_cached.fnFinishSpawningActor ? m_cached.fnFinishSpawningActor
                                                   : (gps ? m_refl->FindFunctionByName(gps, L"FinishSpawningActor") : nullptr);
    if (!gps || !camCls || !fnBegin || !fnFin) return nullptr;

    uint16_t psz = 0;
    std::vector<ReflFieldDesc> parms;
    if (!m_refl->InspectFunctionParams(fnBegin, psz, parms)) return nullptr;
    std::vector<uint8_t> buf(std::max<size_t>(64, (static_cast<size_t>(psz) + 15u) & ~size_t(15u)), 0);

    bool wroteCtx = false;
    bool wroteCls = false;
    const ReflFieldDesc* retParm = nullptr;
    for (const auto& p : parms) {
        if (p.flags & 0x0000000000000400ULL) {
            retParm = &p;
            continue;
        }
        if (p.name == L"WorldContextObject") {
            if (!m_refl->WriteObjectAtAddr(p.prop, buf.data() + p.offset, worldCtx)) return nullptr;
            wroteCtx = true;
        } else if (p.name == L"ActorClass") {
            if (!m_refl->WriteObjectAtAddr(p.prop, buf.data() + p.offset, camCls)) return nullptr;
            wroteCls = true;
        } else if (p.name == L"SpawnTransform") {
            if (!WriteTransformRaw(buf.data() + p.offset, loc, rot)) return nullptr;
        } else if (p.name == L"CollisionHandlingOverride") {
            WriteIntToAddr(buf.data() + p.offset, p.size, 1 /*AlwaysSpawn*/);
        }
    }
    if (!wroteCtx || !wroteCls || !retParm || !m_refl->CallProcessEvent(gps, fnBegin, buf.data()) || ShouldAbortCurrentGtOp()) return nullptr;
    void* actor = m_refl->ReadObjectFromAddr(retParm->prop, buf.data() + retParm->offset);
    if (!m_refl->IsValidObject(actor)) return nullptr;

    auto destroyDeferred = [&]() {
        if (!m_refl->IsValidObject(actor)) return;
        void* fnDestroy = m_cached.fnK2DestroyActor ? m_cached.fnK2DestroyActor
                                                    : m_refl->FindFunctionByName(actor, L"K2_DestroyActor");
        if (!fnDestroy) return;
        uint8_t dbuf[64]{};
        (void)m_refl->CallProcessEvent(actor, fnDestroy, dbuf);
    };

    uint16_t fsz = 0;
    std::vector<ReflFieldDesc> fparms;
    if (!m_refl->InspectFunctionParams(fnFin, fsz, fparms)) {
        destroyDeferred();
        return nullptr;
    }
    std::vector<uint8_t> fbuf(std::max<size_t>(64, (static_cast<size_t>(fsz) + 15u) & ~size_t(15u)), 0);
    bool wroteActor = false;
    for (const auto& p : fparms) {
        if (p.name == L"Actor") {
            if (!m_refl->WriteObjectAtAddr(p.prop, fbuf.data() + p.offset, actor)) {
                destroyDeferred();
                return nullptr;
            }
            wroteActor = true;
        } else if (p.name == L"SpawnTransform") {
            if (!WriteTransformRaw(fbuf.data() + p.offset, loc, rot)) {
                destroyDeferred();
                return nullptr;
            }
        }
    }
    if (!wroteActor || !m_refl->CallProcessEvent(gps, fnFin, fbuf.data()) || ShouldAbortCurrentGtOp()) {
        destroyDeferred();
        return nullptr;
    }
    SetActorLocationAndRotationOnGt(actor, loc, rot);
    return ShouldAbortCurrentGtOp() ? nullptr : actor;
}

bool CameraSequencerController::SetActorLocationAndRotationOnGt(void* actor, const Vec3& loc, const Rot3& rot) {
    if (!m_refl || !m_refl->IsValidObject(actor) || !m_layouts.vec.valid || !m_layouts.rot.valid) return false;
    void* uFn = m_cached.fnK2SetActorLocationAndRotation ? m_cached.fnK2SetActorLocationAndRotation
                                                         : m_refl->FindFunctionByName(actor, L"K2_SetActorLocationAndRotation");
    if (!uFn) return false;
    uint16_t psz = 0;
    std::vector<ReflFieldDesc> parms;
    if (!m_refl->InspectFunctionParams(uFn, psz, parms)) return false;
    std::vector<uint8_t> buf(std::max<size_t>(64, (static_cast<size_t>(psz) + 15u) & ~size_t(15u)), 0);
    for (const auto& p : parms) {
        if (p.flags & 0x0000000000000400ULL) continue;
        if (p.name == L"NewLocation") {
            if (!WriteVec3Raw(buf.data() + p.offset, loc)) return false;
        } else if (p.name == L"NewRotation") {
            if (!WriteRot3Raw(buf.data() + p.offset, rot)) return false;
        } else if (p.name == L"bSweep" && p.className == L"BoolProperty") {
            if (!m_refl->WriteBoolInContainer(p.prop, buf.data(), false)) return false;
        } else if (p.name == L"bTeleport" && p.className == L"BoolProperty") {
            if (!m_refl->WriteBoolInContainer(p.prop, buf.data(), true)) return false;
        }
    }
    return m_refl->CallProcessEvent(actor, uFn, buf.data());
}

bool CameraSequencerController::GetActorLocationOnGt(void* actor, Vec3& outLoc) {
    if (!m_refl || !m_refl->IsValidObject(actor)) return false;
    void* uFn = m_cached.fnK2GetActorLocation ? m_cached.fnK2GetActorLocation : m_refl->FindFunctionByName(actor, L"K2_GetActorLocation");
    if (!uFn) return false;
    uint16_t psz = 0;
    std::vector<ReflFieldDesc> parms;
    if (!m_refl->InspectFunctionParams(uFn, psz, parms)) return false;
    std::vector<uint8_t> buf(std::max<size_t>(64, (static_cast<size_t>(psz) + 15u) & ~size_t(15u)), 0);
    const ReflFieldDesc* retParm = nullptr;
    for (const auto& p : parms) {
        if (p.flags & 0x0000000000000400ULL) { retParm = &p; break; }
    }
    if (!retParm || !m_refl->CallProcessEvent(actor, uFn, buf.data())) return false;
    return ReadVec3Raw(buf.data() + retParm->offset, outLoc);
}

bool CameraSequencerController::GetActorRotationOnGt(void* actor, Rot3& outRot) {
    if (!m_refl || !m_refl->IsValidObject(actor)) return false;
    void* uFn = m_cached.fnK2GetActorRotation ? m_cached.fnK2GetActorRotation : m_refl->FindFunctionByName(actor, L"K2_GetActorRotation");
    if (!uFn) return false;
    uint16_t psz = 0;
    std::vector<ReflFieldDesc> parms;
    if (!m_refl->InspectFunctionParams(uFn, psz, parms)) return false;
    std::vector<uint8_t> buf(std::max<size_t>(64, (static_cast<size_t>(psz) + 15u) & ~size_t(15u)), 0);
    const ReflFieldDesc* retParm = nullptr;
    for (const auto& p : parms) {
        if (p.flags & 0x0000000000000400ULL) { retParm = &p; break; }
    }
    if (!retParm || !m_refl->CallProcessEvent(actor, uFn, buf.data())) return false;
    return ReadRot3Raw(buf.data() + retParm->offset, outRot);
}

void CameraSequencerController::ApplyCameraLensOnGt(void* camActor, const CameraSpec& spec) {
    if (!m_refl || !m_refl->IsValidObject(camActor)) return;
    void* camComp = m_refl->ReadObjectPropByName(camActor, L"CameraComponent");
    if (!m_refl->IsValidObject(camComp)) {
        void* fnGetCam = m_cached.fnGetCameraComponent ? m_cached.fnGetCameraComponent : m_refl->FindFunctionByName(camActor, L"GetCameraComponent");
        if (fnGetCam) {
            uint16_t psz = 0;
            std::vector<ReflFieldDesc> parms;
            if (m_refl->InspectFunctionParams(fnGetCam, psz, parms)) {
                std::vector<uint8_t> buf(std::max<size_t>(64, (static_cast<size_t>(psz) + 15u) & ~size_t(15u)), 0);
                for (const auto& p : parms) {
                    if ((p.flags & 0x0000000000000400ULL) && m_refl->CallProcessEvent(camActor, fnGetCam, buf.data())) {
                        camComp = m_refl->ReadObjectFromAddr(p.prop, buf.data() + p.offset);
                        break;
                    }
                }
            }
        }
    }
    if (!m_refl->IsValidObject(camComp)) return;

    if (spec.hasFov) {
        void* fnFov = m_cached.fnSetFieldOfView ? m_cached.fnSetFieldOfView : m_refl->FindFunctionByName(camComp, L"SetFieldOfView");
        bool invoked = false;
        if (fnFov) {
            uint16_t psz = 0;
            std::vector<ReflFieldDesc> parms;
            if (m_refl->InspectFunctionParams(fnFov, psz, parms)) {
                std::vector<uint8_t> buf(std::max<size_t>(64, (static_cast<size_t>(psz) + 15u) & ~size_t(15u)), 0);
                for (const auto& p : parms) {
                    if (!(p.flags & 0x0000000000000400ULL)) {
                        WriteScalarToAddr(buf.data() + p.offset, p.size, spec.fov);
                        invoked = m_refl->CallProcessEvent(camComp, fnFov, buf.data());
                        break;
                    }
                }
            }
        }
        if (!invoked) m_refl->WriteFloatOrDoublePropByName(camComp, L"FieldOfView", spec.fov);
    }
    if (spec.hasAspectRatio) {
        m_refl->WriteFloatOrDoublePropByName(camComp, L"AspectRatio", spec.aspectRatio);
    }
    if (spec.hasConstrainAspect) {
        m_refl->WriteBoolPropByName(camComp, L"bConstrainAspectRatio", spec.constrainAspect);
    }
}

void* CameraSequencerController::FindFollowTargetActorOnGt(const CameraSpec& spec, void* pc) {
    if (!m_refl) return nullptr;
    if (spec.targetClass.empty() && spec.targetActorName.empty()) {
        void* pawn = m_refl->IsValidObject(pc) ? m_refl->ReadObjectPropByName(pc, L"AcknowledgedPawn") : nullptr;
        if (!m_refl->IsValidObject(pawn) && m_refl->IsValidObject(pc)) {
            pawn = m_refl->ReadObjectPropByName(pc, L"Pawn");
        }
        return m_refl->IsValidObject(pawn) ? pawn : nullptr;
    }

    std::vector<std::wstring> names;
    auto find = [&](const wchar_t* cls) {
        return spec.targetActorName.empty() ? m_refl->FindAllByClass(cls) : m_refl->FindNamedCandidates(cls, names);
    };
    std::vector<void*> candidates;
    if (!spec.targetClass.empty()) candidates = find(spec.targetClass.c_str());
    if (candidates.empty()) candidates = find(L"Actor");
    for (size_t i = 0; i < candidates.size(); ++i) {
        void* actor = candidates[i];
        if (!m_refl->IsValidObject(actor)) continue;
        if (!spec.targetClass.empty()) {
            const auto clsChain = m_refl->GetClassAndSuperNames(actor);
            bool clsOk = false;
            for (const auto& cn : clsChain) {
                if (ContainsCaseInsensitiveW(cn, spec.targetClass)) {
                    clsOk = true;
                    break;
                }
            }
            if (!clsOk) continue;
        }
        if (!spec.targetActorName.empty()) {
            if (i >= names.size() || !ContainsCaseInsensitiveW(names[i], spec.targetActorName)) continue;
        }
        return actor;
    }
    return nullptr;
}

void* CameraSequencerController::ResolveSocketMeshOnGt(void* actor, const std::wstring& socketName) {
    if (!m_refl || !m_refl->IsValidObject(actor) || socketName.empty()) return nullptr;
    auto checkMesh = [&](void* comp) -> bool {
        if (!m_refl->IsValidObject(comp)) return false;
        void* fnDoes = m_cached.fnDoesSocketExist ? m_cached.fnDoesSocketExist : m_refl->FindFunctionByName(comp, L"DoesSocketExist");
        if (!fnDoes) return false;
        uint16_t psz = 0;
        std::vector<ReflFieldDesc> parms;
        if (!m_refl->InspectFunctionParams(fnDoes, psz, parms)) return false;
        std::vector<uint8_t> buf(std::max<size_t>(64, (static_cast<size_t>(psz) + 15u) & ~size_t(15u)), 0);
        const ReflFieldDesc* retParm = nullptr;
        for (const auto& p : parms) {
            if (p.flags & 0x0000000000000400ULL) retParm = &p;
            else if (p.className == L"NameProperty") m_refl->WriteNameToBuffer(socketName.c_str(), buf.data() + p.offset, p.size);
        }
        if (!retParm || !m_refl->CallProcessEvent(comp, fnDoes, buf.data())) return false;
        bool exists = false;
        return m_refl->ReadBoolFromContainer(retParm->prop, buf.data(), exists) && exists;
    };

    void* primaryMesh = m_refl->ReadObjectPropByName(actor, L"Mesh");
    if (checkMesh(primaryMesh)) return primaryMesh;

    const auto allMeshes = m_refl->FindAllByClass(L"SkeletalMeshComponent");
    for (void* comp : allMeshes) {
        if (!m_refl->IsValidObject(comp)) continue;
        if (m_refl->GetOuterObject(comp) == actor || m_refl->ReadObjectPropByName(comp, L"Owner") == actor) {
            if (checkMesh(comp)) return comp;
        }
    }
    return nullptr;
}

bool CameraSequencerController::QuerySocketLocationOnGt(void* skelComp, const std::wstring& socketName, Vec3& outLoc) {
    if (!m_refl || !m_refl->IsValidObject(skelComp) || socketName.empty()) return false;
    void* fnLoc = m_cached.fnGetSocketLocation ? m_cached.fnGetSocketLocation : m_refl->FindFunctionByName(skelComp, L"GetSocketLocation");
    if (!fnLoc) return false;
    uint16_t psz = 0;
    std::vector<ReflFieldDesc> parms;
    if (!m_refl->InspectFunctionParams(fnLoc, psz, parms)) return false;
    std::vector<uint8_t> buf(std::max<size_t>(64, (static_cast<size_t>(psz) + 15u) & ~size_t(15u)), 0);
    const ReflFieldDesc* retParm = nullptr;
    for (const auto& p : parms) {
        if (p.flags & 0x0000000000000400ULL) retParm = &p;
        else if (p.className == L"NameProperty") m_refl->WriteNameToBuffer(socketName.c_str(), buf.data() + p.offset, p.size);
    }
    if (!retParm || !m_refl->CallProcessEvent(skelComp, fnLoc, buf.data())) return false;
    return ReadVec3Raw(buf.data() + retParm->offset, outLoc);
}

void CameraSequencerController::PushUndoEntryUnique(UndoEntry entry) {
    for (const auto& existing : m_undoStack) {
        if (existing.scope == entry.scope && existing.kind == entry.kind && existing.target == entry.target) {
            if (entry.kind != UndoKind::SequenceFrameRange && entry.kind != UndoKind::SequenceCameraCuts) {
                return;
            }
            if (existing.sessionId == entry.sessionId) {
                return;
            }
        }
    }
    if (entry.applySeq == 0) entry.applySeq = AllocateApplySeq();
    if (entry.scope == UndoScope::Session) {
        m_liveSessionUndoCountAtomic.fetch_add(1, std::memory_order_release);
    }
    m_undoStack.push_back(std::move(entry));
}

bool CameraSequencerController::HandoffCameraCutsBaselineOnGt(
    const WeakObjectHandle& seqPlayer, uint64_t engApplySeq, bool origWasDisabled)
{
    bool handedOff = false;
    for (auto& e : m_undoStack) {
        if (e.scope == UndoScope::Persistent && e.kind == UndoKind::SequenceCameraCuts &&
            e.target == seqPlayer && e.applySeq > engApplySeq)
        {
            e.wasDisabled = origWasDisabled;
            handedOff     = true;
        }
    }
    for (auto& e : m_deferredUndo) {
        if (e.scope == UndoScope::Persistent && e.kind == UndoKind::SequenceCameraCuts &&
            e.target == seqPlayer && e.applySeq > engApplySeq)
        {
            e.wasDisabled = origWasDisabled;
            handedOff     = true;
        }
    }
    return handedOff;
}

bool CameraSequencerController::ForceDisableCutsForPlayerOnGt(void* seqPlayer, UndoScope scope, uint64_t sessionId) {
    if (ShouldAbortCurrentGtOp() || !m_refl->IsValidObject(seqPlayer)) return false;
    void* fnGetDis = m_refl->FindFunctionByName(seqPlayer, L"GetDisableCameraCuts");
    if (!fnGetDis) fnGetDis = m_refl->FindFunctionByName(seqPlayer, L"IsCameraCutsDisabled");
    bool readOrigOk   = false;
    bool prevDisabled = false;
    if (fnGetDis) {
        uint16_t psz = 0;
        std::vector<ReflFieldDesc> parms;
        if (m_refl->InspectFunctionParams(fnGetDis, psz, parms)) {
            std::vector<uint8_t> buf(std::max<size_t>(64, (static_cast<size_t>(psz) + 15u) & ~size_t(15u)), 0);
            for (const auto& p : parms) {
                if ((p.flags & 0x0000000000000400ULL) && p.className == L"BoolProperty" &&
                    m_refl->CallProcessEvent(seqPlayer, fnGetDis, buf.data()))
                {
                    if (!ShouldAbortCurrentGtOp()) {
                        readOrigOk = m_refl->ReadBoolFromContainer(p.prop, buf.data(), prevDisabled);
                    }
                    break;
                }
            }
        }
    }
    if (ShouldAbortCurrentGtOp()) return false;
    if (!readOrigOk) {
        // Never fabricate orig=false if original DisableCameraCuts state could not be read!
        return false;
    }

    void* fnSetDis = m_cached.fnSeqSetDisableCameraCuts ? m_cached.fnSeqSetDisableCameraCuts
                                                       : m_refl->FindFunctionByName(seqPlayer, L"SetDisableCameraCuts");
    if (!fnSetDis) return false;
    uint16_t psz = 0;
    std::vector<ReflFieldDesc> parms;
    if (!m_refl->InspectFunctionParams(fnSetDis, psz, parms)) return false;
    std::vector<uint8_t> buf(std::max<size_t>(64, (static_cast<size_t>(psz) + 15u) & ~size_t(15u)), 0);
    for (const auto& p : parms) {
        if (!(p.flags & 0x0000000000000400ULL) && p.className == L"BoolProperty") {
            if (!m_refl->WriteBoolInContainer(p.prop, buf.data(), true)) return false;
            UndoEntry cutUndo{};
            cutUndo.scope       = scope;
            cutUndo.sessionId   = sessionId;
            cutUndo.kind        = UndoKind::SequenceCameraCuts;
            cutUndo.target      = m_refl->MakeWeak(seqPlayer);
            cutUndo.wasDisabled = prevDisabled;
            PushUndoEntryUnique(std::move(cutUndo));
            const bool callOk = m_refl->CallProcessEvent(seqPlayer, fnSetDis, buf.data());
            if (ShouldAbortCurrentGtOp()) return false;
            return callOk;
        }
    }
    return false;
}

bool CameraSequencerController::DisableAllSequenceCutsOnGt(UndoScope scope, uint64_t sessionId) {
    if (ShouldAbortCurrentGtOp()) return false;
    bool allOk = true;
    std::vector<void*> skippedOrHandledPlayers;
    auto pruneMapFor = [&](void* sp) {
        if (!m_refl) return;
        m_createdSeqMap.erase(
            std::remove_if(m_createdSeqMap.begin(), m_createdSeqMap.end(),
                [&](const CreatedSeqEntry& e) {
                    void* p = m_refl->ResolveWeak(e.player);
                    return !p || !m_refl->IsValidObject(p) || (sp && p == sp);
                }),
            m_createdSeqMap.end());
    };
    const auto seqActors = m_refl->FindAllByClass(L"LevelSequenceActor");
    for (void* actor : seqActors) {
        if (ShouldAbortCurrentGtOp()) return false;
        if (!m_refl->IsValidObject(actor)) continue;
        void* sp = m_refl->ReadObjectPropByName(actor, L"SequencePlayer");
        bool actorDying = false;
        if (m_refl->ReadBoolPropByName(actor, L"bActorIsBeingDestroyed", actorDying) && actorDying) {
            if (sp) {
                skippedOrHandledPlayers.push_back(sp);
                pruneMapFor(sp);
            }
            continue;
        }
        if (sp) {
            if (IsDormantOrDestroyedSeqPlayerOnGt(sp)) {
                skippedOrHandledPlayers.push_back(sp);
                continue;
            }
            if (std::find(skippedOrHandledPlayers.begin(), skippedOrHandledPlayers.end(), sp) == skippedOrHandledPlayers.end()) {
                skippedOrHandledPlayers.push_back(sp);
                if (!ForceDisableCutsForPlayerOnGt(sp, scope, sessionId)) allOk = false;
            }
        }
    }
    const auto players = m_refl->FindAllByClass(L"LevelSequencePlayer");
    for (void* sp : players) {
        if (ShouldAbortCurrentGtOp()) return false;
        if (std::find(skippedOrHandledPlayers.begin(), skippedOrHandledPlayers.end(), sp) != skippedOrHandledPlayers.end()) {
            continue;
        }
        if (IsDormantOrDestroyedSeqPlayerOnGt(sp)) {
            skippedOrHandledPlayers.push_back(sp);
            continue;
        }
        skippedOrHandledPlayers.push_back(sp);
        if (!ForceDisableCutsForPlayerOnGt(sp, scope, sessionId)) allOk = false;
    }
    return allOk && !ShouldAbortCurrentGtOp();
}

bool CameraSequencerController::TryHandoffCameraCutBeforeWriteOnGt(const UndoEntry& entry) {
    if (entry.applySeq == 0) return false;
    UndoEntry* bestCamEntry = nullptr;
    auto consider = [&](std::vector<UndoEntry>& vec) {
        for (auto& e : vec) {
            if (e.kind == UndoKind::SequenceCameraCuts &&
                e.target == entry.target &&
                e.applySeq > entry.applySeq)
            {
                if (!bestCamEntry || e.applySeq < bestCamEntry->applySeq) {
                    bestCamEntry = &e;
                }
            }
        }
    };
    consider(m_undoStack);
    consider(m_deferredUndo);

    const uint64_t camSeq = bestCamEntry ? bestCamEntry->applySeq : 0;
    const uint64_t engSeq = m_hookHost
        ? m_hookHost->GetEngineGtCameraCutApplySeqOnGt(entry.target, entry.applySeq)
        : 0;

    if (bestCamEntry && (engSeq == 0 || camSeq < engSeq)) {
        bestCamEntry->wasDisabled = entry.wasDisabled;
        return true;
    }
    if (engSeq > entry.applySeq && m_hookHost &&
        m_hookHost->TryHandoffCameraCutToEngineGt(entry.target, entry.applySeq, entry.wasDisabled))
    {
        return true;
    }
    return false;
}

bool CameraSequencerController::TryHandoffViewTargetBeforeWriteOnGt(const UndoEntry& entry) {
    if (entry.applySeq == 0) return false;
    UndoEntry* bestVtEntry = nullptr;
    auto consider = [&](std::vector<UndoEntry>& vec) {
        for (auto& e : vec) {
            if (e.kind == UndoKind::PlayerViewTarget &&
                e.target == entry.target &&
                e.applySeq > entry.applySeq)
            {
                if (!bestVtEntry || e.applySeq < bestVtEntry->applySeq) {
                    bestVtEntry = &e;
                }
            }
        }
    };
    consider(m_undoStack);
    consider(m_deferredUndo);
    if (!bestVtEntry) return false;
    bestVtEntry->auxObj             = entry.auxObj;
    bestVtEntry->origPendingVt      = entry.origPendingVt;
    bestVtEntry->origBlendTimeToGo  = entry.origBlendTimeToGo;
    bestVtEntry->origBlendTotalTime = entry.origBlendTotalTime;
    bestVtEntry->hasOrigBlendParams = entry.hasOrigBlendParams;
    bestVtEntry->origBlendFunc      = entry.origBlendFunc;
    bestVtEntry->origBlendExp       = entry.origBlendExp;
    bestVtEntry->origLockOutgoing   = entry.origLockOutgoing;
    return true;
}

bool CameraSequencerController::TryHandoffSequenceFrameRangeBeforeWriteOnGt(const UndoEntry& entry) {
    if (entry.applySeq == 0) return false;
    UndoEntry* bestEntry = nullptr;
    auto consider = [&](std::vector<UndoEntry>& vec) {
        for (auto& e : vec) {
            if (e.kind == UndoKind::SequenceFrameRange &&
                e.target == entry.target &&
                e.applySeq > entry.applySeq)
            {
                if (!bestEntry || e.applySeq < bestEntry->applySeq) {
                    bestEntry = &e;
                }
            }
        }
    };
    consider(m_undoStack);
    consider(m_deferredUndo);
    if (!bestEntry) return false;
    bestEntry->origStartFrame     = entry.origStartFrame;
    bestEntry->origDurationFrames = entry.origDurationFrames;
    bestEntry->origEndSubFrame    = entry.origEndSubFrame;
    bestEntry->hadSubFramesParam  = entry.hadSubFramesParam;
    bestEntry->hasOrigCursor      = entry.hasOrigCursor;
    bestEntry->origCurFrame       = entry.origCurFrame;
    bestEntry->origCurSubFrame    = entry.origCurSubFrame;
    return true;
}

bool CameraSequencerController::CallSetViewTargetWithBlendOnGt(
    void* pc, void* targetActor, float blendTimeSec,
    uint8_t blendFunc, float blendExp, bool lockOutgoing)
{
    if (ShouldAbortCurrentGtOp() || !m_refl || !m_refl->IsValidObject(pc) || !m_refl->IsValidObject(targetActor)) {
        return false;
    }
    void* fnSetVt = m_cached.fnSetViewTargetWithBlend ? m_cached.fnSetViewTargetWithBlend
                                                      : m_refl->FindFunctionByName(pc, L"SetViewTargetWithBlend");
    if (!fnSetVt) return false;
    uint16_t psz = 0;
    std::vector<ReflFieldDesc> parms;
    if (!m_refl->InspectFunctionParams(fnSetVt, psz, parms)) return false;
    std::vector<uint8_t> buf(std::max<size_t>(64, (static_cast<size_t>(psz) + 15u) & ~size_t(15u)), 0);
    bool wroteTarget = false;
    for (const auto& p : parms) {
        if (p.flags & 0x0000000000000400ULL) continue;
        if (p.name == L"NewViewTarget") {
            if (!m_refl->WriteObjectAtAddr(p.prop, buf.data() + p.offset, targetActor)) return false;
            wroteTarget = true;
        } else if (p.name == L"BlendTime") {
            WriteScalarToAddr(buf.data() + p.offset, p.size, static_cast<double>(blendTimeSec));
        } else if (p.name == L"BlendFunc") {
            WriteIntToAddr(buf.data() + p.offset, p.size, static_cast<int64_t>(blendFunc));
        } else if (p.name == L"BlendExp") {
            WriteScalarToAddr(buf.data() + p.offset, p.size, static_cast<double>(blendExp));
        } else if ((p.name == L"bLockOutgoing" || p.name == L"LockOutgoing") && p.className == L"BoolProperty") {
            if (!m_refl->WriteBoolInContainer(p.prop, buf.data(), lockOutgoing)) return false;
        }
    }
    if (!wroteTarget) return false;
    const bool ok = m_refl->CallProcessEvent(pc, fnSetVt, buf.data());
    if (ShouldAbortCurrentGtOp()) return false;
    return ok;
}

bool CameraSequencerController::ReadPcmBlendParamsOnGt(
    void* pcm, float& outBlendTime, uint8_t& outFunc, float& outExp, bool& outLockOutgoing)
{
    outBlendTime    = 0.0f;
    outFunc         = 0;
    outExp          = 0.0f;
    outLockOutgoing = false;
    if (!m_refl || !m_refl->IsValidObject(pcm)) return false;
    ReflFieldDesc bpDesc{};
    if (!m_refl->FindPropertyDesc(pcm, L"BlendParams", bpDesc) || bpDesc.className != L"StructProperty") {
        return false;
    }
    RawStructInfo bpInfo{};
    if (!m_refl->InspectStructLayout(L"/Script/Engine.ViewTargetTransitionParams", bpInfo)) {
        return false;
    }
    const uint8_t* bpBase = static_cast<const uint8_t*>(pcm) + bpDesc.offset;
    bool gotTime = false, gotFunc = false, gotExp = false, gotLock = false;
    for (const auto& f : bpInfo.fields) {
        if (f.name == L"BlendTime") {
            double tv = 0.0;
            if (ReadScalarFromAddr(bpBase + f.offset, f.size, tv)) {
                outBlendTime = static_cast<float>(tv);
                gotTime      = true;
            }
        } else if (f.name == L"BlendFunction") {
            int64_t fv = 0;
            if (ReadIntFromAddr(bpBase + f.offset, f.size, fv)) {
                outFunc = static_cast<uint8_t>(fv);
                gotFunc = true;
            }
        } else if (f.name == L"BlendExp") {
            double ev = 0.0;
            if (ReadScalarFromAddr(bpBase + f.offset, f.size, ev)) {
                outExp = static_cast<float>(ev);
                gotExp = true;
            }
        } else if ((f.name == L"bLockOutgoing" || f.name == L"LockOutgoing") && f.className == L"BoolProperty") {
            bool lv = false;
            if (m_refl->ReadBoolFromContainer(f.prop, bpBase, lv)) {
                outLockOutgoing = lv;
                gotLock         = true;
            }
        }
    }
    return gotTime && gotFunc && gotExp && gotLock;
}

bool CameraSequencerController::WritePcmBlendParamsOnGt(
    void* pcm, float blendTime, uint8_t blendFunc, float blendExp, bool lockOutgoing, bool& outHandled)
{
    outHandled = false;
    if (!m_refl || !m_refl->IsValidObject(pcm)) return false;
    ReflFieldDesc bpDesc{};
    if (!m_refl->FindPropertyDesc(pcm, L"BlendParams", bpDesc) || bpDesc.className != L"StructProperty") {
        return true;
    }
    RawStructInfo bpInfo{};
    if (!m_refl->InspectStructLayout(L"/Script/Engine.ViewTargetTransitionParams", bpInfo)) {
        return false;
    }
    outHandled = true;
    uint8_t* bpBase = static_cast<uint8_t*>(pcm) + bpDesc.offset;
    bool wroteTime = false, wroteFunc = false, wroteExp = false, wroteLock = false;
    for (const auto& f : bpInfo.fields) {
        if (f.name == L"BlendTime") {
            WriteScalarToAddr(bpBase + f.offset, f.size, static_cast<double>(blendTime));
            wroteTime = true;
        } else if (f.name == L"BlendFunction") {
            WriteIntToAddr(bpBase + f.offset, f.size, static_cast<int64_t>(blendFunc));
            wroteFunc = true;
        } else if (f.name == L"BlendExp") {
            WriteScalarToAddr(bpBase + f.offset, f.size, static_cast<double>(blendExp));
            wroteExp = true;
        } else if ((f.name == L"bLockOutgoing" || f.name == L"LockOutgoing") && f.className == L"BoolProperty") {
            wroteLock = m_refl->WriteBoolInContainer(f.prop, bpBase, lockOutgoing);
        }
    }
    if (!(wroteTime && wroteFunc && wroteExp && wroteLock)) return false;
    float rbTime = 0.0f;
    uint8_t rbFunc = 0;
    float rbExp = 0.0f;
    bool rbLock = false;
    return ReadPcmBlendParamsOnGt(pcm, rbTime, rbFunc, rbExp, rbLock) &&
           std::fabs(rbTime - blendTime) <= 1e-3f &&
           rbFunc == blendFunc &&
           std::fabs(rbExp - blendExp) <= 1e-3f &&
           rbLock == lockOutgoing;
}

void* CameraSequencerController::ReadPcmViewTargetActorOnGt(void* pcm, const wchar_t* propName) {
    if (!m_refl || !m_refl->IsValidObject(pcm) || !propName) return nullptr;
    ReflFieldDesc desc{};
    if (!m_refl->FindPropertyDesc(pcm, propName, desc)) return nullptr;
    if (desc.className == L"ObjectProperty" || desc.className == L"ObjectPtrProperty") {
        return m_refl->ReadObjectPropByName(pcm, propName);
    }
    if (desc.className == L"StructProperty") {
        RawStructInfo tvt{};
        if (!m_refl->InspectStructLayout(L"/Script/Engine.TViewTarget", tvt)) return nullptr;
        for (const auto& f : tvt.fields) {
            if (f.name == L"Target" && (f.className == L"ObjectProperty" || f.className == L"ObjectPtrProperty")) {
                return m_refl->ReadObjectFromAddr(f.prop, static_cast<const uint8_t*>(pcm) + desc.offset + f.offset);
            }
        }
    }
    return nullptr;
}

bool CameraSequencerController::WritePcmViewTargetActorOnGt(
    void* pcm, const wchar_t* propName, void* targetActor, bool& outHandled)
{
    outHandled = false;
    if (!m_refl || !m_refl->IsValidObject(pcm) || !propName) return false;
    ReflFieldDesc desc{};
    if (!m_refl->FindPropertyDesc(pcm, propName, desc)) return true;
    outHandled = true;
    if (desc.className == L"ObjectProperty" || desc.className == L"ObjectPtrProperty") {
        if (!m_refl->WriteObjectPropByName(pcm, propName, targetActor)) return false;
        return m_refl->ReadObjectPropByName(pcm, propName) == targetActor;
    }
    if (desc.className == L"StructProperty") {
        RawStructInfo tvt{};
        if (!m_refl->InspectStructLayout(L"/Script/Engine.TViewTarget", tvt)) return false;
        for (const auto& f : tvt.fields) {
            if (f.name == L"Target" && (f.className == L"ObjectProperty" || f.className == L"ObjectPtrProperty")) {
                uint8_t* addr = static_cast<uint8_t*>(pcm) + desc.offset + f.offset;
                if (!m_refl->WriteObjectAtAddr(f.prop, addr, targetActor)) return false;
                return m_refl->ReadObjectFromAddr(f.prop, addr) == targetActor;
            }
        }
        return false;
    }
    return false;
}

bool CameraSequencerController::PinViewTargetOnGt(void* pc, void* camActor) {
    if (ShouldAbortCurrentGtOp() || !m_refl->IsValidObject(pc) || !m_refl->IsValidObject(camActor)) return false;
    const bool setVtOk = CallSetViewTargetWithBlendOnGt(pc, camActor, 0.0f, 0, 0.0f, false);
    if (ShouldAbortCurrentGtOp()) return false;

    // Pillar 3: Directly pin APlayerCameraManager.{ViewTarget, PendingViewTarget, BlendTimeToGo} as well,
    // failing closed if present reflected fields cannot be written or fail post-write readback verification.
    bool pcmVtWritten    = false;
    bool pcmPropsOk      = true;
    bool hasPcmPropCheck = false;
    void* pcm = m_refl->ReadObjectPropByName(pc, L"PlayerCameraManager");
    if (ShouldAbortCurrentGtOp()) return false;
    if (m_refl->IsValidObject(pcm)) {
        bool vtHandled = false;
        const bool vtOk = WritePcmViewTargetActorOnGt(pcm, L"ViewTarget", camActor, vtHandled);
        if (vtHandled) {
            hasPcmPropCheck = true;
            pcmVtWritten    = vtOk;
            pcmPropsOk     &= vtOk;
        }

        bool pvtHandled = false;
        const bool pvtOk = WritePcmViewTargetActorOnGt(pcm, L"PendingViewTarget", nullptr, pvtHandled);
        if (pvtHandled) {
            hasPcmPropCheck = true;
            pcmPropsOk     &= pvtOk;
        }

        ReflFieldDesc blendDesc{};
        if (m_refl->FindPropertyDesc(pcm, L"BlendTimeToGo", blendDesc)) {
            hasPcmPropCheck = true;
            double rbBlend = 1.0;
            const bool blendOk = m_refl->WriteFloatOrDoublePropByName(pcm, L"BlendTimeToGo", 0.0) &&
                                 m_refl->ReadFloatOrDoublePropByName(pcm, L"BlendTimeToGo", rbBlend) &&
                                 std::fabs(rbBlend) <= 1e-6;
            pcmPropsOk &= blendOk;
        }
        bool bpHandled = false;
        const bool bpOk = WritePcmBlendParamsOnGt(pcm, 0.0f, 0, 0.0f, false, bpHandled);
        if (bpHandled) {
            hasPcmPropCheck = true;
            pcmPropsOk     &= bpOk;
        }
        if (ShouldAbortCurrentGtOp()) return false;
    }

    // Verify GetViewTarget() readback if available AND fail closed if Pillar 3 writes failed.
    void* fnGetVt = m_cached.fnGetViewTarget ? m_cached.fnGetViewTarget : m_refl->FindFunctionByName(pc, L"GetViewTarget");
    if (fnGetVt) {
        uint16_t psz = 0;
        std::vector<ReflFieldDesc> parms;
        if (m_refl->InspectFunctionParams(fnGetVt, psz, parms)) {
            std::vector<uint8_t> buf(std::max<size_t>(64, (static_cast<size_t>(psz) + 15u) & ~size_t(15u)), 0);
            for (const auto& p : parms) {
                if ((p.flags & 0x0000000000000400ULL) && m_refl->CallProcessEvent(pc, fnGetVt, buf.data())) {
                    if (ShouldAbortCurrentGtOp()) return false;
                    void* curVt = m_refl->ReadObjectFromAddr(p.prop, buf.data() + p.offset);
                    return (curVt == camActor) && (!hasPcmPropCheck || pcmPropsOk);
                }
            }
        }
    }
    if (hasPcmPropCheck && !pcmPropsOk) return false;
    return setVtOk || pcmVtWritten;
}

CameraSequencerController::CameraLayerState* CameraSequencerController::ActiveCamLayer() {
    if (m_sessionCam.active) return &m_sessionCam;
    if (m_persistentCam.active) return &m_persistentCam;
    return nullptr;
}

const CameraSequencerController::CameraLayerState* CameraSequencerController::ActiveCamLayer() const {
    if (m_sessionCam.active) return &m_sessionCam;
    if (m_persistentCam.active) return &m_persistentCam;
    return nullptr;
}

const std::vector<CameraSequencerController::SeqRangeRule>& CameraSequencerController::ActiveSeqRules() const {
    if (!m_sessionSeqRules.empty()) return m_sessionSeqRules;
    return m_persistentSeqRules;
}

CameraSequencerController::UndoScope CameraSequencerController::ActiveSeqScope() const {
    return !m_sessionSeqRules.empty() ? UndoScope::Session : UndoScope::Persistent;
}

uint64_t CameraSequencerController::ActiveSeqSessionId() const {
    return !m_sessionSeqRules.empty() ? m_sessionSeqId : 0;
}

void CameraSequencerController::ApplyFollowPoseOnGt(double dtSec) {
    CameraLayerState* lay = ActiveCamLayer();
    if (ShouldAbortCurrentGtOp() || !lay || !lay->active) return;
    void* camActor = m_refl->ResolveWeak(lay->lockedCam);
    if (!m_refl->IsValidObject(camActor)) return;

    if (lay->timelineTriggered && dtSec > 0.0) {
        lay->timelineElapsedSec += dtSec;
    }

    // Evaluate keyframed overrides or static parameters at lay->timelineElapsedSec
    Vec3 offset = lay->spec.offset;
    Vec3 loc = lay->spec.location;
    Rot3 rot = lay->spec.rotation;
    Vec3 lookAtOff = lay->spec.lookAtOffset;
    double fov = lay->spec.fov;
    bool hasRotOverride = lay->spec.hasRotation;
    bool hasLocOverride = lay->spec.hasLocation;
    bool hasFovOverride = lay->spec.hasFov;

    if (!lay->spec.keyframes.empty()) {
        const auto& kfs = lay->spec.keyframes;
        const double tEval = lay->timelineTriggered ? lay->timelineElapsedSec : 0.0;
        size_t i0 = 0;
        size_t i1 = 0;
        if (tEval <= kfs.front().tSec) {
            i0 = i1 = 0;
        } else if (tEval >= kfs.back().tSec) {
            i0 = i1 = kfs.size() - 1;
        } else {
            for (size_t i = 0; i + 1 < kfs.size(); ++i) {
                if (tEval >= kfs[i].tSec && tEval <= kfs[i + 1].tSec) {
                    i0 = i;
                    i1 = i + 1;
                    break;
                }
            }
        }
        const auto& k0 = kfs[i0];
        const auto& k1 = kfs[i1];
        double alpha = 0.0;
        if (i1 != i0 && k1.tSec > k0.tSec) {
            alpha = ApplyEase(nullptr, static_cast<int>(k1.ease), (tEval - k0.tSec) / (k1.tSec - k0.tSec));
        }

        if (k0.hasOffset || k1.hasOffset) {
            Vec3 o0 = k0.hasOffset ? k0.offset : lay->spec.offset;
            Vec3 o1 = k1.hasOffset ? k1.offset : o0;
            offset.x = LerpScalar(o0.x, o1.x, alpha);
            offset.y = LerpScalar(o0.y, o1.y, alpha);
            offset.z = LerpScalar(o0.z, o1.z, alpha);
        }
        if (k0.hasLocation || k1.hasLocation) {
            Vec3 l0 = k0.hasLocation ? k0.location : lay->spec.location;
            Vec3 l1 = k1.hasLocation ? k1.location : l0;
            loc.x = LerpScalar(l0.x, l1.x, alpha);
            loc.y = LerpScalar(l0.y, l1.y, alpha);
            loc.z = LerpScalar(l0.z, l1.z, alpha);
            hasLocOverride = true;
        }
        if (k0.hasRotation || k1.hasRotation) {
            Rot3 r0 = k0.hasRotation ? k0.rotation : lay->spec.rotation;
            Rot3 r1 = k1.hasRotation ? k1.rotation : r0;
            rot.pitch = LerpAngleDeg(r0.pitch, r1.pitch, alpha);
            rot.yaw   = LerpAngleDeg(r0.yaw, r1.yaw, alpha);
            rot.roll  = LerpAngleDeg(r0.roll, r1.roll, alpha);
            hasRotOverride = true;
        }
        if (k0.hasLookOffset || k1.hasLookOffset) {
            Vec3 lo0 = k0.hasLookOffset ? k0.lookAtOffset : lay->spec.lookAtOffset;
            Vec3 lo1 = k1.hasLookOffset ? k1.lookAtOffset : lo0;
            lookAtOff.x = LerpScalar(lo0.x, lo1.x, alpha);
            lookAtOff.y = LerpScalar(lo0.y, lo1.y, alpha);
            lookAtOff.z = LerpScalar(lo0.z, lo1.z, alpha);
        }
        if (k0.hasFov || k1.hasFov) {
            double f0 = k0.hasFov ? k0.fov : lay->spec.fov;
            double f1 = k1.hasFov ? k1.fov : f0;
            fov            = LerpScalar(f0, f1, alpha);
            hasFovOverride = true;
        }
    }

    Vec3 desiredLoc = loc;
    Rot3 desiredRot = rot;

    if (lay->spec.mode == CameraMode::Follow) {
        void* pc = m_refl->ResolveWeak(lay->lockedPc);
        void* target = m_refl->ResolveWeak(lay->followTarget);
        if (!m_refl->IsValidObject(target)) {
            lay->followTarget = {};
            lay->followSkelComp = {};
            const bool enumerate = !lay->spec.targetClass.empty() || !lay->spec.targetActorName.empty();
            if (enumerate && (lay->lastSearchFrame == m_followFrame || m_followClockSec < lay->nextSearchSec)) return;
            lay->lastSearchFrame = m_followFrame;
            target = FindFollowTargetActorOnGt(lay->spec, pc);
            if (!target && enumerate) {
                lay->nextSearchSec = m_followClockSec + lay->searchDelaySec;
                lay->searchDelaySec = std::min(1.0, lay->searchDelaySec * 2.0);
                return;
            }
            lay->nextSearchSec = 0.0;
            lay->searchDelaySec = 0.25;
            lay->followTarget = m_refl->MakeWeak(target);
            if (target && !lay->spec.socketName.empty()) {
                lay->followSkelComp = m_refl->MakeWeak(ResolveSocketMeshOnGt(target, lay->spec.socketName));
            }
        }
        if (ShouldAbortCurrentGtOp() || !m_refl->IsValidObject(target)) return;

        Vec3 anchor{};
        void* skel = m_refl->ResolveWeak(lay->followSkelComp);
        if (!m_refl->IsValidObject(skel) || !QuerySocketLocationOnGt(skel, lay->spec.socketName, anchor)) {
            if (ShouldAbortCurrentGtOp() || !GetActorLocationOnGt(target, anchor)) return;
        }
        if (ShouldAbortCurrentGtOp()) return;

        Rot3 targetRot{};
        GetActorRotationOnGt(target, targetRot);
        if (ShouldAbortCurrentGtOp()) return;
        if (!lay->hasInitialTargetYaw) {
            lay->initialTargetYaw    = targetRot.yaw;
            lay->hasInitialTargetYaw = true;
        }

        double refYawDeg = 0.0;
        if (lay->spec.yawMode == YawMode::LockInitial) refYawDeg = lay->initialTargetYaw;
        else if (lay->spec.yawMode == YawMode::FollowActor || lay->spec.yawMode == YawMode::LockOn) refYawDeg = targetRot.yaw;

        if (lay->spec.relativeToTarget && !hasLocOverride) {
            const double rad = refYawDeg * kDegToRad;
            const double cy = std::cos(rad);
            const double sy = std::sin(rad);
            desiredLoc.x = anchor.x + offset.x * cy - offset.y * sy;
            desiredLoc.y = anchor.y + offset.x * sy + offset.y * cy;
            desiredLoc.z = anchor.z + offset.z;
        } else if (!hasLocOverride) {
            desiredLoc.x = anchor.x + offset.x;
            desiredLoc.y = anchor.y + offset.y;
            desiredLoc.z = anchor.z + offset.z;
        }

        if (lay->spec.yawMode == YawMode::LockOn && !hasRotOverride) {
            Vec3 aimTarget{ anchor.x + lookAtOff.x, anchor.y + lookAtOff.y, anchor.z + lookAtOff.z };
            const double dx = aimTarget.x - desiredLoc.x;
            const double dy = aimTarget.y - desiredLoc.y;
            const double dz = aimTarget.z - desiredLoc.z;
            const double horiz = std::sqrt(dx * dx + dy * dy);
            desiredRot.yaw   = std::atan2(dy, dx) * kRadToDeg;
            desiredRot.pitch = std::atan2(dz, std::max(horiz, 1e-6)) * kRadToDeg;
            desiredRot.roll  = 0.0;
        } else if (!hasRotOverride) {
            desiredRot.pitch = 0.0;
            desiredRot.yaw   = refYawDeg;
            desiredRot.roll  = 0.0;
        }
    } else if (!hasLocOverride && lay->spec.hasOffset) {
        desiredLoc = lay->spec.offset;
    }

    if (lay->spec.smoothHz > 0.0 && lay->hasSmoothedPose && dtSec > 0.0) {
        const double alpha = Clamp01(1.0 - std::exp(-lay->spec.smoothHz * dtSec));
        lay->smoothedLoc.x = LerpScalar(lay->smoothedLoc.x, desiredLoc.x, alpha);
        lay->smoothedLoc.y = LerpScalar(lay->smoothedLoc.y, desiredLoc.y, alpha);
        lay->smoothedLoc.z = LerpScalar(lay->smoothedLoc.z, desiredLoc.z, alpha);
        lay->smoothedRot.pitch = LerpAngleDeg(lay->smoothedRot.pitch, desiredRot.pitch, alpha);
        lay->smoothedRot.yaw   = LerpAngleDeg(lay->smoothedRot.yaw, desiredRot.yaw, alpha);
        lay->smoothedRot.roll  = LerpAngleDeg(lay->smoothedRot.roll, desiredRot.roll, alpha);
        lay->smoothedFov       = LerpScalar(lay->smoothedFov, fov, alpha);
    } else {
        lay->smoothedLoc     = desiredLoc;
        lay->smoothedRot     = desiredRot;
        lay->smoothedFov     = fov;
        lay->hasSmoothedPose = true;
    }

    SetActorLocationAndRotationOnGt(camActor, lay->smoothedLoc, lay->smoothedRot);
    if (ShouldAbortCurrentGtOp()) return;
    if (hasFovOverride) {
        CameraSpec tmp = lay->spec;
        tmp.hasFov     = true;
        tmp.fov        = lay->smoothedFov;
        ApplyCameraLensOnGt(camActor, tmp);
    }
}

bool CameraSequencerController::ApplyCameraCtlOnGt(const CameraSpec& spec, UndoScope scope, uint64_t sessionId, std::string& outErr) {
    outErr.clear();
    if (ShouldAbortCurrentGtOp()) {
        outErr = "reflection_not_attached_or_unloading";
        return false;
    }
    ScopedCamSeqDispatchGuard guard;
    if (spec.mode == CameraMode::Keep) return true;
    if (spec.mode == CameraMode::Restore || spec.mode == CameraMode::NativeSeq) {
        const bool ok = RestoreScopeOnGt(scope, sessionId, false, true);
        RefreshActiveMaskAndHooksOnGt();
        UpdatePublishedStatusSnapshot();
        if (!ok) outErr = "restore_incomplete";
        return ok;
    }
    if (scope == UndoScope::Persistent && m_sessionCam.active) {
        outErr = "session_camera_lock_active";
        return false;
    }

    void* world = nullptr;
    void* pc    = m_refl->FindPlayerController0(nullptr);
    if (pc) world = m_refl->GetWorldOf(pc);
    if (!world) {
        void* gs = m_refl->ResolveGameplayStaticsCdo();
        world    = gs ? m_refl->GetWorldOf(gs) : nullptr;
    }
    if (ShouldAbortCurrentGtOp() || !m_refl->IsValidObject(pc) || !m_refl->IsValidObject(world)) {
        outErr = "player_controller_or_world_unavailable";
        return false;
    }
    {
        const WeakObjectHandle curW = m_refl->MakeWeak(world);
        if (!curW.IsNull()) {
            if (m_lastObservedWorld.IsNull()) {
                m_lastObservedWorld = curW;
            } else if (curW != m_lastObservedWorld) {
                ++m_localWorldGen;
                m_lastObservedWorld = curW;
                HandleWorldTravelOnGt(world);
                RefreshCachesOnGt(m_hookHost ? m_hookHost->GetCurrentWorldGeneration() + m_localWorldGen : m_localWorldGen,
                                  true, m_cached.rangesReady);
            }
        }
    }
    if (!m_layouts.transform.valid || !m_layouts.vec.valid || !m_layouts.rot.valid) {
        outErr = "core_math_struct_layout_unavailable";
        return false;
    }

    CameraLayerState& targetLayer = (scope == UndoScope::Session) ? m_sessionCam : m_persistentCam;
    if (targetLayer.active) {
        RestoreScopeOnGt(scope, sessionId, false, true);
        if (ShouldAbortCurrentGtOp()) {
            outErr = "mod_unloading";
            return false;
        }
    }

    // In UE4/UE5 `APlayerCameraManager::GetViewTarget()` returns `PendingViewTarget.Target` whenever an A->B
    // blend is active! Read `pcm->ViewTarget.Target` first so we capture the true outgoing ViewTarget A
    // and never compare `PendingViewTarget.Target` against itself (`B != B == false`).
    void* pcm = m_refl->ReadObjectPropByName(pc, L"PlayerCameraManager");
    if (ShouldAbortCurrentGtOp()) { outErr = "mod_unloading"; return false; }

    void* origVt = nullptr;
    if (m_refl->IsValidObject(pcm)) {
        origVt = ReadPcmViewTargetActorOnGt(pcm, L"ViewTarget");
    }
    if (!m_refl->IsValidObject(origVt)) {
        void* fnGetVt = m_cached.fnGetViewTarget ? m_cached.fnGetViewTarget : m_refl->FindFunctionByName(pc, L"GetViewTarget");
        if (fnGetVt) {
            uint16_t psz = 0;
            std::vector<ReflFieldDesc> parms;
            if (m_refl->InspectFunctionParams(fnGetVt, psz, parms)) {
                std::vector<uint8_t> buf(std::max<size_t>(64, (static_cast<size_t>(psz) + 15u) & ~size_t(15u)), 0);
                for (const auto& p : parms) {
                    if ((p.flags & 0x0000000000000400ULL) && m_refl->CallProcessEvent(pc, fnGetVt, buf.data())) {
                        if (ShouldAbortCurrentGtOp()) { outErr = "mod_unloading"; return false; }
                        origVt = m_refl->ReadObjectFromAddr(p.prop, buf.data() + p.offset);
                        break;
                    }
                }
            }
        }
    }
    if (!m_refl->IsValidObject(origVt)) {
        origVt = pc;
    }

    CameraSpec effSpec = spec;
    Vec3 initLoc = effSpec.hasLocation ? effSpec.location : Vec3{ 0.0, 0.0, 100.0 };
    Rot3 initRot = effSpec.hasRotation ? effSpec.rotation : Rot3{};
    if (origVt && m_refl->IsValidObject(origVt)) {
        if (!effSpec.hasLocation) {
            GetActorLocationOnGt(origVt, initLoc);
            if (effSpec.hasOffset) {
                initLoc.x += effSpec.offset.x;
                initLoc.y += effSpec.offset.y;
                initLoc.z += effSpec.offset.z;
            }
            effSpec.location    = initLoc;
            effSpec.hasLocation = (effSpec.mode != CameraMode::Follow);
        }
        if (!effSpec.hasRotation && effSpec.mode != CameraMode::Follow) {
            GetActorRotationOnGt(origVt, initRot);
            effSpec.rotation    = initRot;
            effSpec.hasRotation = true;
        }
    }
    WeakObjectHandle origPendingWeak{};
    double origBlendTime      = 0.0;
    float origBlendTotalTime  = 0.0f;
    bool hasOrigBlendParams   = false;
    uint8_t origBlendFunc     = 0;
    float origBlendExp        = 0.0f;
    bool origLockOutgoing     = false;
    if (m_refl->IsValidObject(pcm)) {
        void* pvt = ReadPcmViewTargetActorOnGt(pcm, L"PendingViewTarget");
        if (m_refl->IsValidObject(pvt) && pvt != origVt) {
            double bt = 0.0;
            ReflFieldDesc bDesc{};
            const bool hasBtProp = m_refl->FindPropertyDesc(pcm, L"BlendTimeToGo", bDesc);
            const bool readBtOk  = hasBtProp && m_refl->ReadFloatOrDoublePropByName(pcm, L"BlendTimeToGo", bt);
            if (!hasBtProp || !readBtOk) {
                outErr = "active_camera_blend_unreflected";
                return false;
            }
            if (bt > 1e-6) {
                if (!ReadPcmBlendParamsOnGt(pcm, origBlendTotalTime, origBlendFunc, origBlendExp, origLockOutgoing)) {
                    outErr = "active_camera_blend_params_unreflected";
                    return false;
                }
                origPendingWeak    = m_refl->MakeWeak(pvt);
                origBlendTime      = bt;
                hasOrigBlendParams = true;
            }
        }
    }
    if (ShouldAbortCurrentGtOp()) { outErr = "mod_unloading"; return false; }

    void* camActor = SpawnCameraActorOnGt(world, initLoc, initRot);
    if (ShouldAbortCurrentGtOp() || !m_refl->IsValidObject(camActor)) {
        outErr = "failed_to_spawn_camera_actor";
        return false;
    }

    // LIFO Push Order: SpawnedCameraActor FIRST so PlayerViewTarget unwinds before DestroyActor runs!
    const uint64_t seqCam = AllocateApplySeq();
    UndoEntry spawnUndo{};
    spawnUndo.scope     = scope;
    spawnUndo.sessionId = sessionId;
    spawnUndo.applySeq  = seqCam;
    spawnUndo.kind      = UndoKind::SpawnedCameraActor;
    spawnUndo.target    = m_refl->MakeWeak(camActor);
    PushUndoEntryUnique(std::move(spawnUndo));
    UndoEntry vtUndo{};
    vtUndo.scope              = scope;
    vtUndo.sessionId          = sessionId;
    vtUndo.applySeq           = seqCam;
    vtUndo.kind               = UndoKind::PlayerViewTarget;
    vtUndo.target             = m_refl->MakeWeak(pc);
    vtUndo.auxObj             = m_refl->MakeWeak(origVt);
    vtUndo.origPendingVt      = origPendingWeak;
    vtUndo.origBlendTimeToGo  = origBlendTime;
    vtUndo.origBlendTotalTime = origBlendTotalTime;
    vtUndo.hasOrigBlendParams = hasOrigBlendParams;
    vtUndo.origBlendFunc      = origBlendFunc;
    vtUndo.origBlendExp       = origBlendExp;
    vtUndo.origLockOutgoing   = origLockOutgoing;
    PushUndoEntryUnique(std::move(vtUndo));

    targetLayer = CameraLayerState{};
    targetLayer.active                  = true;
    targetLayer.antiCutActive           = true;
    targetLayer.scope                   = scope;
    targetLayer.sessionId               = sessionId;
    targetLayer.spec                    = effSpec;
    targetLayer.lockedPc                = m_refl->MakeWeak(pc);
    targetLayer.lockedCam               = m_refl->MakeWeak(camActor);
    targetLayer.timelineTriggered       = (spec.trigger == TriggerSource::Immediate);
    targetLayer.holdElapsedZeroThisTick = targetLayer.timelineTriggered;
    if (targetLayer.timelineTriggered) ++m_triggerFiredCount;

    if (spec.mode == CameraMode::Follow) {
        void* tgt = FindFollowTargetActorOnGt(spec, pc);
        if (ShouldAbortCurrentGtOp() || !m_refl->IsValidObject(tgt)) {
            RestoreScopeOnGt(scope, sessionId, false, true);
            outErr = "follow_target_actor_not_found";
            return false;
        }
        targetLayer.followTarget = m_refl->MakeWeak(tgt);
        if (!spec.socketName.empty()) {
            void* skel = ResolveSocketMeshOnGt(tgt, spec.socketName);
            if (ShouldAbortCurrentGtOp() || !m_refl->IsValidObject(skel)) {
                RestoreScopeOnGt(scope, sessionId, false, true);
                outErr = "follow_target_socket_not_found";
                return false;
            }
            targetLayer.followSkelComp = m_refl->MakeWeak(skel);
        }
        ApplyFollowPoseOnGt(0.0);
    } else if (spec.mode == CameraMode::Wide && !spec.hasFov) {
        CameraSpec wideLens = spec;
        wideLens.hasFov     = true;
        wideLens.fov        = 105.0;
        ApplyCameraLensOnGt(camActor, wideLens);
    } else {
        ApplyCameraLensOnGt(camActor, spec);
    }
    if (ShouldAbortCurrentGtOp()) { outErr = "mod_unloading"; return false; }

    if (!DisableAllSequenceCutsOnGt(scope, sessionId)) {
        RestoreScopeOnGt(scope, sessionId, false, true);
        outErr = "failed_to_disable_sequence_camera_cuts";
        return false;
    }
    if (!PinViewTargetOnGt(pc, camActor)) {
        if (!ShouldAbortCurrentGtOp()) {
            RestoreScopeOnGt(scope, sessionId, false, true);
        }
        outErr = ShouldAbortCurrentGtOp() ? "mod_unloading" : "failed_to_pin_view_target";
        return false;
    }

    SyncAtomicFlagsOnGt();
    RefreshActiveMaskAndHooksOnGt();
    UpdatePublishedStatusSnapshot();
    return true;
}

bool CameraSequencerController::ReadPlayerQualifiedTime(void* seqPlayer, void* uFn, int32_t& outFrame, float& outSubFrame) {
    outFrame    = 0;
    outSubFrame = 0.0f;
    if (ShouldAbortCurrentGtOp() || !m_refl->IsValidObject(seqPlayer) || !uFn) return false;
    if (!m_layouts.hasFrameNumber || !m_layouts.hasFrameTime || !m_layouts.hasQualifiedFrameTime) return false;
    uint16_t psz = 0;
    std::vector<ReflFieldDesc> parms;
    if (!m_refl->InspectFunctionParams(uFn, psz, parms)) return false;
    std::vector<uint8_t> buf(std::max<size_t>(64, (static_cast<size_t>(psz) + 15u) & ~size_t(15u)), 0);
    const ReflFieldDesc* retParm = nullptr;
    for (const auto& p : parms) {
        if (p.flags & 0x0000000000000400ULL) { retParm = &p; break; }
    }
    if (!retParm || !m_refl->CallProcessEvent(seqPlayer, uFn, buf.data()) || ShouldAbortCurrentGtOp()) return false;
    const size_t fnOff = static_cast<size_t>(retParm->offset) + m_layouts.qftOffTime + m_layouts.ftOffFrameNumber + m_layouts.fnNumOffValue;
    const size_t sfOff = static_cast<size_t>(retParm->offset) + m_layouts.qftOffTime + m_layouts.ftOffSubFrame;
    if (fnOff + sizeof(int32_t) > buf.size() || sfOff + sizeof(float) > buf.size()) return false;
    std::memcpy(&outFrame, buf.data() + fnOff, sizeof(int32_t));
    std::memcpy(&outSubFrame, buf.data() + sfOff, sizeof(float));
    return true;
}

bool CameraSequencerController::InvokeSetFrameRange(
    void* seqPlayer, int32_t startFrame, int32_t durationFrames, float subFrames, int32_t& outArgCount, bool* outHasSubFrames)
{
    outArgCount = 0;
    if (outHasSubFrames) *outHasSubFrames = false;
    if (ShouldAbortCurrentGtOp() || !m_refl->IsValidObject(seqPlayer)) return false;
    void* fnSet = m_cached.fnSeqSetFrameRange ? m_cached.fnSeqSetFrameRange : m_refl->FindFunctionByName(seqPlayer, L"SetFrameRange");
    if (!fnSet) return false;
    uint16_t psz = 0;
    std::vector<ReflFieldDesc> parms;
    if (!m_refl->InspectFunctionParams(fnSet, psz, parms)) return false;

    std::vector<const ReflFieldDesc*> nonRet;
    nonRet.reserve(parms.size());
    for (const auto& p : parms) {
        if (p.flags & 0x0000000000000400ULL) return false; // SetFrameRange has void return; reject unexpected return params
        nonRet.push_back(&p);
    }
    if (nonRet.size() < 2 || nonRet.size() > 3) return false;

    const ReflFieldDesc* pStart = nullptr;
    const ReflFieldDesc* pDur   = nullptr;
    const ReflFieldDesc* pSub   = nullptr;
    auto isIntField = [](const ReflFieldDesc& f) {
        return (f.className == L"IntProperty" || f.className == L"UInt32Property" || f.className == L"Int64Property") &&
               (f.size == 4 || f.size == 8);
    };
    auto isScalarField = [](const ReflFieldDesc& f) {
        return (f.className == L"FloatProperty" || f.className == L"DoubleProperty") &&
               (f.size == 4 || f.size == 8);
    };

    for (size_t i = 0; i < nonRet.size(); ++i) {
        const auto& p = *nonRet[i];
        if (p.name == L"StartFrame") pStart = &p;
        else if (p.name == L"Duration") pDur = &p;
        else if (p.name == L"SubFrames") pSub = &p;
    }
    if (!pStart && nonRet[0]->name.empty()) pStart = nonRet[0];
    if (!pDur && nonRet[1]->name.empty()) pDur = nonRet[1];
    if (nonRet.size() == 3 && !pSub && nonRet[2]->name.empty()) pSub = nonRet[2];

    if (!pStart || !pDur || pStart == pDur) return false;
    if (!isIntField(*pStart) || !isIntField(*pDur)) return false;
    if (nonRet.size() == 3 && (!pSub || !isScalarField(*pSub))) return false;

    const size_t minNeeded = static_cast<size_t>(psz);
    auto fits = [&](const ReflFieldDesc* f, size_t bufLen) {
        return f->offset >= 0 && f->size > 0 && static_cast<size_t>(f->offset) + static_cast<size_t>(f->size) <= bufLen;
    };
    std::vector<uint8_t> buf(std::max<size_t>(64, (minNeeded + 15u) & ~size_t(15u)), 0);
    if (!fits(pStart, buf.size()) || !fits(pDur, buf.size()) || (pSub && !fits(pSub, buf.size()))) {
        return false;
    }

    WriteIntToAddr(buf.data() + pStart->offset, pStart->size, startFrame);
    WriteIntToAddr(buf.data() + pDur->offset, pDur->size, durationFrames);
    if (pSub) {
        WriteScalarToAddr(buf.data() + pSub->offset, pSub->size, static_cast<double>(subFrames));
    }
    outArgCount = static_cast<int32_t>(nonRet.size());
    if (outHasSubFrames) *outHasSubFrames = (pSub != nullptr);
    return m_refl->CallProcessEvent(seqPlayer, fnSet, buf.data());
}

bool CameraSequencerController::InvokeSetPlaybackPosition(void* seqPlayer, int32_t targetFrame, float subFrame) {
    if (ShouldAbortCurrentGtOp() || !m_refl->IsValidObject(seqPlayer)) return false;
    if (!m_layouts.hasPlaybackParams || !m_layouts.hasFrameTime || !m_layouts.hasFrameNumber) return false;
    void* fnPos = m_cached.fnSeqSetPlaybackPosition ? m_cached.fnSeqSetPlaybackPosition
                                                    : m_refl->FindFunctionByName(seqPlayer, L"SetPlaybackPosition");
    if (!fnPos) return false;
    uint16_t psz = 0;
    std::vector<ReflFieldDesc> parms;
    if (!m_refl->InspectFunctionParams(fnPos, psz, parms)) return false;
    std::vector<uint8_t> buf(std::max<size_t>(64, (static_cast<size_t>(psz) + 15u) & ~size_t(15u)), 0);
    for (const auto& p : parms) {
        if (p.flags & 0x0000000000000400ULL) continue;
        if (p.className == L"StructProperty") {
            auto* stBase = buf.data() + p.offset;
            const size_t fnOff = static_cast<size_t>(m_layouts.ppOffFrame) + m_layouts.ftOffFrameNumber + m_layouts.fnNumOffValue;
            const size_t sfOff = static_cast<size_t>(m_layouts.ppOffFrame) + m_layouts.ftOffSubFrame;
            if (p.offset + fnOff + sizeof(int32_t) <= buf.size()) {
                std::memcpy(stBase + fnOff, &targetFrame, sizeof(int32_t));
            }
            if (p.offset + sfOff + sizeof(float) <= buf.size()) {
                std::memcpy(stBase + sfOff, &subFrame, sizeof(float));
            }
            if (m_layouts.ppHasPosType) {
                WriteIntToAddr(stBase + m_layouts.ppOffPosType, m_layouts.ppSizePosType, 0);
            }
            if (m_layouts.ppHasUpdateMethod) {
                WriteIntToAddr(stBase + m_layouts.ppOffUpdateMethod, m_layouts.ppSizeUpdateMethod, 1); // EUpdatePositionMethod::Jump (never trigger events)
            }
            if (m_layouts.ppHasHasJumped && m_layouts.ppHasJumpedProp) {
                if (!m_refl->WriteBoolInContainer(m_layouts.ppHasJumpedProp, stBase, true)) return false;
            }
            break;
        }
    }
    return m_refl->CallProcessEvent(seqPlayer, fnPos, buf.data());
}

bool CameraSequencerController::ApplySinglePlayerRangeOnGt(
    void* seqPlayer, const std::wstring& seqName, const SeqRangeRule& rule, UndoScope scope, uint64_t sessionId, AppliedRangeReadback& outRb)
{
    outRb = AppliedRangeReadback{};
    outRb.playerName        = (m_refl && m_refl->IsValidObject(seqPlayer)) ? WideToUtf8Str(m_refl->GetObjectFullName(seqPlayer)) : "";
    outRb.sequenceName      = WideToUtf8Str(seqName);
    outRb.requestedStart    = rule.startFrame;
    outRb.requestedDuration = rule.durationFrames;
    if (ShouldAbortCurrentGtOp() || !m_refl->IsValidObject(seqPlayer)) {
        outRb.error = "invalid_sequence_player";
        return false;
    }

    void* fnStart = m_cached.fnSeqGetStartTime ? m_cached.fnSeqGetStartTime : m_refl->FindFunctionByName(seqPlayer, L"GetStartTime");
    void* fnCur   = m_cached.fnSeqGetCurrentTime ? m_cached.fnSeqGetCurrentTime : m_refl->FindFunctionByName(seqPlayer, L"GetCurrentTime");
    void* fnEnd   = m_cached.fnSeqGetEndTime ? m_cached.fnSeqGetEndTime : m_refl->FindFunctionByName(seqPlayer, L"GetEndTime");

    int32_t origStart = 0, origEnd = 0, origCur = 0;
    float origStartSub = 0.0f, origEndSub = 0.0f, origCurSub = 0.0f;
    const bool hasOrigStart = ReadPlayerQualifiedTime(seqPlayer, fnStart, origStart, origStartSub);
    const bool hasOrigEnd   = ReadPlayerQualifiedTime(seqPlayer, fnEnd, origEnd, origEndSub);
    const int64_t origDur64 = (hasOrigStart && hasOrigEnd) ? (static_cast<int64_t>(origEnd) - static_cast<int64_t>(origStart)) : 0;
    if (!hasOrigStart || !hasOrigEnd || origDur64 <= 0 || origDur64 > INT32_MAX) {
        // Fail closed before mutating SetFrameRange so we never overwrite a range we cannot restore!
        outRb.error = "original_range_unreadable";
        return false;
    }
    const bool hasOrigCursor = ReadPlayerQualifiedTime(seqPlayer, fnCur, origCur, origCurSub);
    const int32_t origDur    = static_cast<int32_t>(origDur64);
    (void)origStartSub;

    // Push undo entry BEFORE invoking SetFrameRange so even if SetFrameRange mutates state and triggers
    // synchronous mod unload inside ProcessEvent, the original frame range & cursor are preserved!
    const WeakObjectHandle weakSp = m_refl->MakeWeak(seqPlayer);
    bool alreadyRecorded = false;
    for (const auto& ex : m_undoStack) {
        if (ex.scope == scope && ex.kind == UndoKind::SequenceFrameRange && ex.target == weakSp && ex.sessionId == sessionId) {
            alreadyRecorded = true;
            break;
        }
    }

    UndoEntry undo{};
    undo.scope              = scope;
    undo.sessionId          = sessionId;
    undo.applySeq           = AllocateApplySeq();
    undo.kind               = UndoKind::SequenceFrameRange;
    undo.target             = weakSp;
    undo.origStartFrame     = origStart;
    undo.origDurationFrames = origDur;
    undo.origEndSubFrame    = origEndSub;
    undo.hadSubFramesParam  = (m_cached.offSetRangeSubFrames >= 0);
    undo.hasOrigCursor      = hasOrigCursor;
    undo.origCurFrame       = origCur;
    undo.origCurSubFrame    = origCurSub;
    if (!alreadyRecorded) {
        PushUndoEntryUnique(undo);
    }

    int32_t argCount = 0;
    bool hasSubFramesParam = false;
    if (!InvokeSetFrameRange(seqPlayer, rule.startFrame, rule.durationFrames, 0.0f, argCount, &hasSubFramesParam)) {
        if (!alreadyRecorded && !ShouldAbortCurrentGtOp()) {
            for (size_t i = m_undoStack.size(); i > 0; --i) {
                const size_t idx = i - 1;
                if (m_undoStack[idx].scope == scope && m_undoStack[idx].kind == UndoKind::SequenceFrameRange &&
                    m_undoStack[idx].target == weakSp && m_undoStack[idx].sessionId == sessionId)
                {
                    m_undoStack.erase(m_undoStack.begin() + static_cast<ptrdiff_t>(idx));
                    SyncAtomicFlagsOnGt();
                    break;
                }
            }
        }
        outRb.paramCountUsed = argCount;
        outRb.error          = ShouldAbortCurrentGtOp() ? "mod_unloading" : "set_frame_range_call_failed";
        return false;
    }
    if (!alreadyRecorded) {
        for (size_t i = m_undoStack.size(); i > 0; --i) {
            auto& ent = m_undoStack[i - 1];
            if (ent.scope == scope && ent.kind == UndoKind::SequenceFrameRange &&
                ent.target == weakSp && ent.sessionId == sessionId)
            {
                ent.hadSubFramesParam = hasSubFramesParam;
                break;
            }
        }
    }
    if (ShouldAbortCurrentGtOp()) {
        outRb.error = "mod_unloading";
        return false;
    }

    int32_t curAfter = rule.startFrame;
    float curAfterSub = 0.0f;
    if (ReadPlayerQualifiedTime(seqPlayer, fnCur, curAfter, curAfterSub)) {
        if (curAfter < rule.startFrame || curAfter >= (rule.startFrame + rule.durationFrames)) {
            if (InvokeSetPlaybackPosition(seqPlayer, rule.startFrame, 0.0f)) {
                InvokeSetFrameRange(seqPlayer, rule.startFrame, rule.durationFrames, 0.0f, argCount);
            }
        }
    }
    if (rule.startPlayback) {
        void* fnPlay = m_cached.fnSeqPlay ? m_cached.fnSeqPlay : m_refl->FindFunctionByName(seqPlayer, L"Play");
        if (fnPlay) {
            uint8_t pbuf[64]{};
            m_refl->CallProcessEvent(seqPlayer, fnPlay, pbuf);
        }
    }

    int32_t actStart = 0, actCur = 0, actEnd = 0;
    float actSub = 0.0f;
    const bool okS = ReadPlayerQualifiedTime(seqPlayer, fnStart, actStart, actSub);
    const bool okC = ReadPlayerQualifiedTime(seqPlayer, fnCur, actCur, actSub);
    const bool okE = ReadPlayerQualifiedTime(seqPlayer, fnEnd, actEnd, actSub);

    outRb.actualStart    = actStart;
    outRb.actualCurrent  = okC ? actCur : actStart;
    outRb.actualEnd      = actEnd;
    outRb.paramCountUsed = argCount;
    outRb.verified       = okS && okE && (actStart == rule.startFrame) && ((actEnd - actStart) == rule.durationFrames);
    if (!outRb.verified) {
        outRb.error = "readback_range_mismatch";
    }
    return outRb.verified;
}

bool CameraSequencerController::ApplySeqRangesOnGt(const std::vector<SeqRangeRule>& rules, UndoScope scope, uint64_t sessionId, std::string& outErr) {
    outErr.clear();
    if (ShouldAbortCurrentGtOp()) {
        outErr = "reflection_not_attached";
        return false;
    }
    ScopedCamSeqDispatchGuard guard;
    std::vector<SeqRangeRule>& targetRules = (scope == UndoScope::Session) ? m_sessionSeqRules : m_persistentSeqRules;
    if (rules.empty()) {
        const bool ok = RestoreScopeOnGt(scope, sessionId, true, false);
        RefreshActiveMaskAndHooksOnGt();
        UpdatePublishedStatusSnapshot();
        if (!ok) outErr = "restore_incomplete";
        return ok;
    }
    if (scope == UndoScope::Persistent && (!m_sessionSeqRules.empty() || m_sessionSeqId != 0)) {
        outErr = "session_sequence_ranges_active";
        return false;
    }

    if (m_lastObservedWorld.IsNull()) {
        void* pc0 = m_refl->FindPlayerController0(nullptr);
        void* w0  = pc0 ? m_refl->GetWorldOf(pc0) : nullptr;
        if (w0) m_lastObservedWorld = m_refl->MakeWeak(w0);
    }
    if (scope == UndoScope::Session) {
        m_sessionSeqId = sessionId;
    }
    targetRules = rules;
    m_lastRangeReadbacks.clear();
    m_readbacksDirty = true;

    struct PlayerInfo { void* sp; std::wstring name; };
    std::vector<PlayerInfo> players;
    auto pushUniquePlayer = [&](void* sp, const std::wstring& nm) {
        if (!m_refl->IsValidObject(sp)) return;
        for (auto& pi : players) {
            if (pi.sp == sp) {
                if (!nm.empty() && !ContainsCaseInsensitiveW(pi.name, nm)) {
                    if (!pi.name.empty()) pi.name += L" ";
                    pi.name += nm;
                }
                return;
            }
        }
        players.push_back({ sp, nm });
    };

    std::vector<void*> skippedPlayers;
    auto pruneMapFor = [&](void* sp) {
        if (!m_refl) return;
        m_createdSeqMap.erase(
            std::remove_if(m_createdSeqMap.begin(), m_createdSeqMap.end(),
                [&](const CreatedSeqEntry& e) {
                    void* p = m_refl->ResolveWeak(e.player);
                    return !p || !m_refl->IsValidObject(p) || (sp && p == sp);
                }),
            m_createdSeqMap.end());
    };
    for (void* actor : m_refl->FindAllByClass(L"LevelSequenceActor")) {
        if (!m_refl->IsValidObject(actor)) continue;
        void* sp = m_refl->ReadObjectPropByName(actor, L"SequencePlayer");
        bool actorDying = false;
        if (m_refl->ReadBoolPropByName(actor, L"bActorIsBeingDestroyed", actorDying) && actorDying) {
            if (sp) {
                skippedPlayers.push_back(sp);
                pruneMapFor(sp);
            }
            continue;
        }
        std::wstring nm = m_refl->GetObjectFullName(actor);
        if (void* asset = m_refl->ReadObjectPropByName(actor, L"LevelSequenceAsset"); m_refl->IsValidObject(asset)) {
            nm += L" " + m_refl->GetObjectFullName(asset);
        }
        if (m_refl->IsValidObject(sp)) {
            if (IsDormantOrDestroyedSeqPlayerOnGt(sp)) {
                skippedPlayers.push_back(sp);
                continue;
            }
            const std::wstring spNm = ResolveSequenceMatchNameOnGt(sp);
            if (!spNm.empty()) nm += L" " + spNm;
        }
        pushUniquePlayer(sp, nm);
    }
    for (void* sp : m_refl->FindAllByClass(L"LevelSequencePlayer")) {
        if (std::find(skippedPlayers.begin(), skippedPlayers.end(), sp) != skippedPlayers.end()) {
            continue;
        }
        if (IsDormantOrDestroyedSeqPlayerOnGt(sp)) {
            skippedPlayers.push_back(sp);
            continue;
        }
        pushUniquePlayer(sp, ResolveSequenceMatchNameOnGt(sp));
    }

    size_t matchedAny = 0;
    for (const auto& rule : rules) {
        const std::wstring wFilter = Utf8ToWideStr(rule.filter);
        for (const auto& pi : players) {
            if (!rule.filter.empty() && rule.filter != "*" && !ContainsCaseInsensitiveW(pi.name, wFilter)) {
                continue;
            }
            ++matchedAny;
            AppliedRangeReadback rb{};
            const bool ok = ApplySinglePlayerRangeOnGt(pi.sp, pi.name, rule, scope, sessionId, rb);
            AppendReadback(rb);
            if (!ok) {
                outErr = rb.error.empty() ? "sequence_set_frame_range_verification_failed" : rb.error;
                RestoreScopeOnGt(scope, sessionId, true, false);
                RefreshActiveMaskAndHooksOnGt();
                UpdatePublishedStatusSnapshot();
                return false;
            }
        }
    }

    if (matchedAny == 0) {
        const bool deferOk = std::any_of(rules.begin(), rules.end(), [](const SeqRangeRule& r) { return r.onNewPlay; });
        if (!deferOk) {
            targetRules.clear();
            if (scope == UndoScope::Session) m_sessionSeqId = 0;
            outErr = "no_matching_level_sequence_player";
            RefreshActiveMaskAndHooksOnGt();
            UpdatePublishedStatusSnapshot();
            return false;
        }
    }

    SyncAtomicFlagsOnGt();
    RefreshActiveMaskAndHooksOnGt();
    UpdatePublishedStatusSnapshot();
    return true;
}

bool CameraSequencerController::RestoreSingleUndoEntryOnGt(const UndoEntry& entry) {
    if (!m_refl) return false;
    void* obj = m_refl->ResolveWeak(entry.target);
    switch (entry.kind) {
        case UndoKind::SequenceFrameRange: {
            if (!m_refl->IsValidObject(obj)) return true;
            if (TryHandoffSequenceFrameRangeBeforeWriteOnGt(entry)) {
                return true;
            }
            if (entry.origDurationFrames <= 0) return false;
            // Transient LevelSequencePlayers finished/unbound before `sequence_ctl []` or `restore`
            // may linger in GUObjectArray until GC with `GetSequence() == nullptr` or collapsed `[0, 0)`.
            bool seqChecked = false;
            if (!HasBoundSequenceOnGt(obj, seqChecked) && seqChecked) {
                return true;
            }
            void* fnStart = m_cached.fnSeqGetStartTime ? m_cached.fnSeqGetStartTime : m_refl->FindFunctionByName(obj, L"GetStartTime");
            void* fnEnd   = m_cached.fnSeqGetEndTime ? m_cached.fnSeqGetEndTime : m_refl->FindFunctionByName(obj, L"GetEndTime");
            void* fnCur   = m_cached.fnSeqGetCurrentTime ? m_cached.fnSeqGetCurrentTime : m_refl->FindFunctionByName(obj, L"GetCurrentTime");
            int32_t preS = 0, preE = 0;
            float preSubS = 0.0f, preSubE = 0.0f;
            if (fnStart && fnEnd &&
                ReadPlayerQualifiedTime(obj, fnStart, preS, preSubS) &&
                ReadPlayerQualifiedTime(obj, fnEnd, preE, preSubE) &&
                preS == 0 && preE == 0)
            {
                return true;
            }
            int32_t dummyArgs = 0;
            bool hasSubParam = entry.hadSubFramesParam;
            if (!InvokeSetFrameRange(obj, entry.origStartFrame, entry.origDurationFrames, entry.origEndSubFrame, dummyArgs, &hasSubParam)) {
                return false;
            }
            if (entry.hasOrigCursor) {
                if (!InvokeSetPlaybackPosition(obj, entry.origCurFrame, entry.origCurSubFrame)) {
                    return false;
                }
            }
            int32_t actS = 0, actE = 0, actC = 0;
            float dummySubS = 0.0f, actEndSub = 0.0f, actCurSub = 0.0f;
            if (!fnStart || !fnEnd ||
                !ReadPlayerQualifiedTime(obj, fnStart, actS, dummySubS) ||
                !ReadPlayerQualifiedTime(obj, fnEnd, actE, actEndSub))
            {
                return false;
            }
            if (actS == 0 && actE == 0) {
                return true;
            }
            if (actS != entry.origStartFrame || (actE - actS) != entry.origDurationFrames) {
                return false;
            }
            if ((hasSubParam || entry.hadSubFramesParam) && std::fabs(actEndSub - entry.origEndSubFrame) > 1e-3f) {
                return false;
            }
            if (entry.hasOrigCursor && fnCur) {
                if (!ReadPlayerQualifiedTime(obj, fnCur, actC, actCurSub) ||
                    actC != entry.origCurFrame || std::fabs(actCurSub - entry.origCurSubFrame) > 1e-3f)
                {
                    bool playChecked = false;
                    const bool playing = IsSequencePlayingOnGt(obj, playChecked);
                    if (playChecked && !playing) {
                        return true;
                    }
                    return false;
                }
            }
            return true;
        }
        case UndoKind::SequenceCameraCuts: {
            if (!m_refl->IsValidObject(obj)) return true;
            if (TryHandoffCameraCutBeforeWriteOnGt(entry)) {
                return true;
            }
            void* fnSetDis = m_cached.fnSeqSetDisableCameraCuts ? m_cached.fnSeqSetDisableCameraCuts
                                                               : m_refl->FindFunctionByName(obj, L"SetDisableCameraCuts");
            if (!fnSetDis) return false;
            uint16_t psz = 0;
            std::vector<ReflFieldDesc> parms;
            if (!m_refl->InspectFunctionParams(fnSetDis, psz, parms)) return false;
            std::vector<uint8_t> buf(std::max<size_t>(64, (static_cast<size_t>(psz) + 15u) & ~size_t(15u)), 0);
            for (const auto& p : parms) {
                if (!(p.flags & 0x0000000000000400ULL) && p.className == L"BoolProperty") {
                    if (!m_refl->WriteBoolInContainer(p.prop, buf.data(), entry.wasDisabled)) return false;
                    return m_refl->CallProcessEvent(obj, fnSetDis, buf.data());
                }
            }
            return false;
        }
        case UndoKind::PlayerViewTarget: {
            if (!m_refl->IsValidObject(obj)) return true;
            if (TryHandoffViewTargetBeforeWriteOnGt(entry)) {
                return true;
            }
            void* origVt     = m_refl->ResolveWeak(entry.auxObj);
            void* restoreTgt = m_refl->IsValidObject(origVt) ? origVt : nullptr;
            if (!restoreTgt) {
                void* pawn = m_refl->ReadObjectPropByName(obj, L"AcknowledgedPawn");
                if (!m_refl->IsValidObject(pawn)) {
                    pawn = m_refl->ReadObjectPropByName(obj, L"Pawn");
                }
                restoreTgt = m_refl->IsValidObject(pawn) ? pawn : obj;
            }

            // Primary ownership handoff back to the game via PlayerController:SetViewTargetWithBlend.
            // If SetViewTargetWithBlend exists and its ProcessEvent call itself returns false, fail closed for retry.
            void* fnSetVt = m_cached.fnSetViewTargetWithBlend ? m_cached.fnSetViewTargetWithBlend
                                                              : m_refl->FindFunctionByName(obj, L"SetViewTargetWithBlend");
            bool handedBack = false;
            if (fnSetVt) {
                handedBack = CallSetViewTargetWithBlendOnGt(obj, restoreTgt, 0.0f, 0, 0.0f, false);
                if (ShouldAbortCurrentGtOp()) return false;
                if (!handedBack) return false;
            }

            // Best-effort PlayerCameraManager / pre-lock transition restoration:
            // Do NOT fail PlayerViewTarget restore or keep stale undo entries when a live game (e.g. combat camera)
            // immediately transitions ViewTarget/PendingViewTarget/BlendTimeToGo/BlendParams inside or after SetViewTargetWithBlend,
            // or when transient blend properties lack writable reflection metadata.
            void* pcm = m_refl->ReadObjectPropByName(obj, L"PlayerCameraManager");
            if (ShouldAbortCurrentGtOp()) return false;
            if (m_refl->IsValidObject(pcm)) {
                void* curPcmVt = ReadPcmViewTargetActorOnGt(pcm, L"ViewTarget");
                if (!fnSetVt || curPcmVt == nullptr || IsTrackedSpawnedCameraOnGt(curPcmVt)) {
                    bool vtH = false;
                    const bool vtOk = WritePcmViewTargetActorOnGt(pcm, L"ViewTarget", restoreTgt, vtH);
                    if (!fnSetVt && vtH && vtOk) handedBack = true;
                    curPcmVt = ReadPcmViewTargetActorOnGt(pcm, L"ViewTarget");
                }
                void* curPcmPvt = ReadPcmViewTargetActorOnGt(pcm, L"PendingViewTarget");
                if (curPcmPvt && IsTrackedSpawnedCameraOnGt(curPcmPvt)) {
                    bool pvtH = false;
                    (void)WritePcmViewTargetActorOnGt(pcm, L"PendingViewTarget", nullptr, pvtH);
                    ReflFieldDesc bDesc{};
                    if (m_refl->FindPropertyDesc(pcm, L"BlendTimeToGo", bDesc)) {
                        (void)m_refl->WriteFloatOrDoublePropByName(pcm, L"BlendTimeToGo", 0.0);
                    }
                }

                if (m_refl->IsValidObject(origVt) && curPcmVt == origVt &&
                    !entry.origPendingVt.IsNull() && entry.origBlendTimeToGo > 1e-6)
                {
                    void* pendingVt = m_refl->ResolveWeak(entry.origPendingVt);
                    if (m_refl->IsValidObject(pendingVt)) {
                        const bool blendCallOk = CallSetViewTargetWithBlendOnGt(
                            obj, pendingVt, static_cast<float>(entry.origBlendTimeToGo),
                            entry.origBlendFunc, entry.origBlendExp, entry.origLockOutgoing);
                        if (ShouldAbortCurrentGtOp()) return false;
                        if (blendCallOk) {
                            void* afterVt  = ReadPcmViewTargetActorOnGt(pcm, L"ViewTarget");
                            void* afterPvt = ReadPcmViewTargetActorOnGt(pcm, L"PendingViewTarget");
                            if (afterVt == origVt && afterPvt == pendingVt) {
                                ReflFieldDesc bDesc{};
                                if (m_refl->FindPropertyDesc(pcm, L"BlendTimeToGo", bDesc)) {
                                    double rbBlend = 0.0;
                                    if (!m_refl->ReadFloatOrDoublePropByName(pcm, L"BlendTimeToGo", rbBlend) ||
                                        std::fabs(rbBlend - entry.origBlendTimeToGo) > 1e-3)
                                    {
                                        (void)m_refl->WriteFloatOrDoublePropByName(pcm, L"BlendTimeToGo", entry.origBlendTimeToGo);
                                    }
                                }
                                if (entry.hasOrigBlendParams) {
                                    const float targetTotal = (entry.origBlendTotalTime > 1e-6f)
                                        ? entry.origBlendTotalTime
                                        : static_cast<float>(entry.origBlendTimeToGo);
                                    float rbTime = 0.0f;
                                    uint8_t rbFunc = 0;
                                    float rbExp = 0.0f;
                                    bool rbLock = false;
                                    if (!ReadPcmBlendParamsOnGt(pcm, rbTime, rbFunc, rbExp, rbLock) ||
                                        std::fabs(rbTime - targetTotal) > 1e-3f ||
                                        rbFunc != entry.origBlendFunc ||
                                        std::fabs(rbExp - entry.origBlendExp) > 1e-3f ||
                                        rbLock != entry.origLockOutgoing)
                                    {
                                        bool bpH = false;
                                        (void)WritePcmBlendParamsOnGt(
                                            pcm, targetTotal, entry.origBlendFunc,
                                            entry.origBlendExp, entry.origLockOutgoing, bpH);
                                    }
                                }
                            }
                        }
                    }
                }
            } else if (!fnSetVt) {
                return false;
            }
            return handedBack;
        }
        case UndoKind::SpawnedCameraActor: {
            if (!m_refl->IsValidObject(obj)) return true;
            void* fnDestroy = m_cached.fnK2DestroyActor ? m_cached.fnK2DestroyActor : m_refl->FindFunctionByName(obj, L"K2_DestroyActor");
            if (!fnDestroy) return false;
            uint8_t buf[64]{};
            return m_refl->CallProcessEvent(obj, fnDestroy, buf);
        }
    }
    return true;
}

bool CameraSequencerController::RestoreScopeOnGt(
    UndoScope scope, uint64_t sessionId, bool includeSeqRanges, bool includeCamera,
    bool resumePersistentIfSession, uint64_t minApplySeq)
{
    ScopedCamSeqDispatchGuard guard;
    if (minApplySeq == 0) {
        if (includeCamera) {
            if (scope == UndoScope::Session && (sessionId == 0 || m_sessionCam.sessionId == sessionId)) {
                m_sessionCam = CameraLayerState{};
            } else if (scope == UndoScope::Persistent) {
                m_persistentCam = CameraLayerState{};
            }
        }
        if (includeSeqRanges) {
            if (scope == UndoScope::Session && (sessionId == 0 || m_sessionSeqId == sessionId)) {
                m_sessionSeqRules.clear();
                m_sessionSeqId = 0;
                if (m_persistentSeqRules.empty()) { m_lastRangeReadbacks.clear(); m_readbacksDirty = true; }
            } else if (scope == UndoScope::Persistent) {
                m_persistentSeqRules.clear();
                if (m_sessionSeqRules.empty()) { m_lastRangeReadbacks.clear(); m_readbacksDirty = true; }
            }
        }
    }

    bool allRestored = true;
    // Strict LIFO reverse iteration! Check unload abort before AND after each call so synchronous
    // unload inside a callback can never corrupt `m_undoStack` iteration!
    for (size_t i = m_undoStack.size(); i > 0; --i) {
        if (ShouldAbortCurrentGtOp()) {
            allRestored = false;
            break;
        }
        const size_t idx = i - 1;
        if (idx >= m_undoStack.size()) continue;
        const UndoEntry e = m_undoStack[idx];
        if (e.scope != scope) continue;
        if (sessionId != 0 && e.sessionId != sessionId) continue;
        if (e.applySeq < minApplySeq) continue;
        const bool isSeqRange = (e.kind == UndoKind::SequenceFrameRange);
        if ((isSeqRange && !includeSeqRanges) || (!isSeqRange && !includeCamera)) continue;
        void* liveTarget = m_refl ? m_refl->ResolveWeak(e.target) : nullptr;
        const bool ok = RestoreSingleUndoEntryOnGt(e);
        if (ShouldAbortCurrentGtOp()) {
            allRestored = false;
            break;
        }
        if (ok || (m_refl && !m_refl->IsValidObject(liveTarget))) {
            if (idx < m_undoStack.size()) {
                m_undoStack.erase(m_undoStack.begin() + static_cast<ptrdiff_t>(idx));
            }
        } else {
            allRestored = false;
        }
    }

    // Resume underlying Persistent camera/sequence layer only when Session finished unwinding and caller wants resume!
    if (resumePersistentIfSession && minApplySeq == 0 && includeCamera && scope == UndoScope::Session &&
        m_persistentCam.active && m_refl && !ShouldAbortCurrentGtOp())
    {
        void* pPc  = m_refl->ResolveWeak(m_persistentCam.lockedPc);
        void* pCam = m_refl->ResolveWeak(m_persistentCam.lockedCam);
        if (m_refl->IsValidObject(pPc) && m_refl->IsValidObject(pCam)) {
            DisableAllSequenceCutsOnGt(UndoScope::Persistent, 0);
            if (!ShouldAbortCurrentGtOp()) PinViewTargetOnGt(pPc, pCam);
            if (!ShouldAbortCurrentGtOp()) ApplyFollowPoseOnGt(0.0);
        } else {
            m_persistentCam = CameraLayerState{};
        }
    }

    SyncAtomicFlagsOnGt();
    RefreshActiveMaskAndHooksOnGt();
    UpdatePublishedStatusSnapshot();
    return allRestored && !ShouldAbortCurrentGtOp();
}

void CameraSequencerController::RefreshActiveMaskAndHooksOnGt() {
    const CameraLayerState* lay = ActiveCamLayer();
    const auto& seqRules = ActiveSeqRules();
    uint32_t mask = 0;
    if (lay && lay->antiCutActive) mask |= kMaskAntiCut;
    if (lay && lay->active && !lay->timelineTriggered && lay->spec.trigger == TriggerSource::OnNewLevelSequencePlay) {
        mask |= kMaskTriggerOnNewSeqPlay;
    }
    if (!seqRules.empty()) mask |= kMaskAutoApplySeqRanges;

    m_camArmed.store(lay != nullptr && lay->active, std::memory_order_release);
    m_activeMask.store(mask, std::memory_order_release);
    const bool want = (mask != 0);
    const bool prevWant = m_wantPeHooks.exchange(want, std::memory_order_acq_rel);
    if (!want && prevWant && m_hookHost) {
        m_hookHost->NotifyCamSeqHooksIdleChanged();
    }
}

void CameraSequencerController::HandleWorldTravelOnGt(void* curWorld) {
    if (!m_refl) return;
    ScopedCamSeqDispatchGuard guard;
    auto isSameWorld = [&](void* obj) -> bool {
        if (!m_refl->IsValidObject(obj)) return false;
        void* ow = m_refl->GetWorldOf(obj);
        return (!ow || ow == curWorld);
    };

    bool invalidateSessionCam    = false;
    bool invalidatePersistentCam = false;
    auto validateLayer = [&](CameraLayerState& lay, bool& outInvalidated) {
        if (!lay.active) return;
        lay.lastSearchFrame = UINT64_MAX;
        lay.nextSearchSec = 0.0;
        lay.searchDelaySec = 0.25;
        if (lay.spec.mode == CameraMode::Follow) {
            lay.followTarget = {};
            lay.followSkelComp = {};
        }
        void* pc  = m_refl->ResolveWeak(lay.lockedPc);
        void* cam = m_refl->ResolveWeak(lay.lockedCam);
        if (!isSameWorld(pc) || !isSameWorld(cam)) {
            outInvalidated = true;
            lay = CameraLayerState{};
            m_lastError = "world_travel_cleared_stale_camera";
        }
    };
    validateLayer(m_sessionCam, invalidateSessionCam);
    validateLayer(m_persistentCam, invalidatePersistentCam);

    // LIFO reverse unwind across old-world / invalidated entries: NEVER drop live modified objects!
    // If an alive cross-world object can be restored now, restore it; if restore fails, move to `m_deferredUndo`.
    for (size_t i = m_undoStack.size(); i > 0; --i) {
        if (ShouldAbortCurrentGtOp()) break;
        const size_t idx = i - 1;
        if (idx >= m_undoStack.size()) continue;
        const UndoEntry e = m_undoStack[idx];
        void* obj = m_refl->ResolveWeak(e.target);
        if (!obj || !m_refl->IsValidObject(obj)) {
            m_undoStack.erase(m_undoStack.begin() + static_cast<ptrdiff_t>(idx));
            continue;
        }
        const bool scopedInvalidated =
            (e.kind != UndoKind::SequenceFrameRange) &&
            ((e.scope == UndoScope::Session && invalidateSessionCam) ||
             (e.scope == UndoScope::Persistent && invalidatePersistentCam));
        if (!isSameWorld(obj) || scopedInvalidated) {
            const bool ok = RestoreSingleUndoEntryOnGt(e);
            if (ShouldAbortCurrentGtOp()) break;
            if (!ok) {
                m_deferredUndo.push_back(e);
            }
            if (idx < m_undoStack.size()) {
                m_undoStack.erase(m_undoStack.begin() + static_cast<ptrdiff_t>(idx));
            }
        }
    }

    m_createdSeqMap.erase(
        std::remove_if(m_createdSeqMap.begin(), m_createdSeqMap.end(),
            [&](const CreatedSeqEntry& e) {
                void* p = m_refl->ResolveWeak(e.player);
                return !p || !isSameWorld(p);
            }),
        m_createdSeqMap.end());
    m_lastRangeReadbacks.clear();
    m_readbacksDirty = true;
    SyncAtomicFlagsOnGt();
    RefreshActiveMaskAndHooksOnGt();
    UpdatePublishedStatusSnapshot();
}

bool CameraSequencerController::IsTrackedSpawnedCameraOnGt(const void* actor) const {
    if (!m_refl || !actor) return false;
    auto matchesVec = [&](const std::vector<UndoEntry>& vec) {
        for (const auto& e : vec) {
            if (e.kind == UndoKind::SpawnedCameraActor && m_refl->ResolveWeak(e.target) == actor) {
                return true;
            }
        }
        return false;
    };
    if (matchesVec(m_undoStack) || matchesVec(m_deferredUndo)) return true;
    if (m_sessionCam.active && m_refl->ResolveWeak(m_sessionCam.lockedCam) == actor) return true;
    if (m_persistentCam.active && m_refl->ResolveWeak(m_persistentCam.lockedCam) == actor) return true;
    return false;
}

void* CameraSequencerController::GetBoundSequenceObjectOnGt(void* seqPlayer, bool& outGetSeqCalled) const {
    outGetSeqCalled = false;
    if (!m_refl || !m_refl->IsValidObject(seqPlayer)) return nullptr;

    void* fnGetSeq = m_cached.fnSeqGetSequence ? m_cached.fnSeqGetSequence
                                               : m_refl->FindFunctionByName(seqPlayer, L"GetSequence");
    if (fnGetSeq) {
        void*    retProp   = nullptr;
        int32_t  retOff    = -1;
        uint16_t parmsSize = 0;
        if (fnGetSeq == m_cached.fnSeqGetSequence && m_cached.propSeqGetSequenceRet && m_cached.offSeqGetSequenceRet >= 0) {
            retProp   = m_cached.propSeqGetSequenceRet;
            retOff    = m_cached.offSeqGetSequenceRet;
            parmsSize = m_cached.seqGetSequenceParmsSize;
        } else {
            std::vector<ReflFieldDesc> parms;
            if (m_refl->InspectFunctionParams(fnGetSeq, parmsSize, parms)) {
                for (const auto& p : parms) {
                    if ((p.flags & 0x0000000000000400ULL) && IsObjectLikePropertyClass(p.className)) {
                        retProp = p.prop;
                        retOff  = p.offset;
                        break;
                    }
                }
            }
        }
        if (retProp && retOff >= 0) {
            const size_t minSz   = static_cast<size_t>(retOff) + sizeof(void*);
            const size_t allocSz = std::max<size_t>({ size_t(64), minSz, (static_cast<size_t>(parmsSize) + 15u) & ~size_t(15u) });
            std::vector<uint8_t> buf(allocSz, 0);
            ScopedCamSeqDispatchGuard guard;
            if (m_refl->CallProcessEvent(seqPlayer, fnGetSeq, buf.data())) {
                outGetSeqCalled = true;
                void* retObj = m_refl->ReadObjectFromAddr(retProp, buf.data() + retOff);
                if (m_refl->IsValidObject(retObj)) return retObj;
            }
        }
    }
    if (void* propSeq = m_refl->ReadObjectPropByName(seqPlayer, L"Sequence"); m_refl->IsValidObject(propSeq)) {
        return propSeq;
    }
    if (void* propAsset = m_refl->ReadObjectPropByName(seqPlayer, L"LevelSequenceAsset"); m_refl->IsValidObject(propAsset)) {
        return propAsset;
    }
    return nullptr;
}

bool CameraSequencerController::HasBoundSequenceOnGt(void* seqPlayer, bool& outChecked) const {
    void* seqObj = GetBoundSequenceObjectOnGt(seqPlayer, outChecked);
    if (m_refl && m_refl->IsValidObject(seqObj)) {
        outChecked = true;
        return true;
    }
    return false;
}

bool CameraSequencerController::IsSequencePlayingOnGt(void* seqPlayer, bool& outChecked) const {
    outChecked = false;
    if (!m_refl || !m_refl->IsValidObject(seqPlayer)) return false;
    void* fnIsPlaying = m_refl->FindFunctionByName(seqPlayer, L"IsPlaying");
    if (!fnIsPlaying) return true;
    uint16_t psz = 0;
    std::vector<ReflFieldDesc> parms;
    if (!m_refl->InspectFunctionParams(fnIsPlaying, psz, parms)) return true;
    for (const auto& p : parms) {
        if ((p.flags & 0x0000000000000400ULL) && p.className == L"BoolProperty") {
            const size_t allocSz = std::max<size_t>(64, (static_cast<size_t>(psz) + 15u) & ~size_t(15u));
            std::vector<uint8_t> buf(allocSz, 0);
            ScopedCamSeqDispatchGuard guard;
            if (m_refl->CallProcessEvent(seqPlayer, fnIsPlaying, buf.data())) {
                bool val = true;
                if (m_refl->ReadBoolFromContainer(p.prop, buf.data(), val)) {
                    outChecked = true;
                    return val;
                }
            }
            break;
        }
    }
    return true;
}

bool CameraSequencerController::IsDormantOrDestroyedSeqPlayerOnGt(void* sp) {
    auto pruneMap = [&](void* target) {
        if (!m_refl) return;
        m_createdSeqMap.erase(
            std::remove_if(m_createdSeqMap.begin(), m_createdSeqMap.end(),
                [&](const CreatedSeqEntry& e) {
                    void* p = m_refl->ResolveWeak(e.player);
                    return !p || !m_refl->IsValidObject(p) || (target && p == target);
                }),
            m_createdSeqMap.end());
    };

    if (!m_refl || !m_refl->IsValidObject(sp)) {
        pruneMap(sp);
        return true;
    }
    if (void* outer = m_refl->GetOuterObject(sp)) {
        bool actorBeingDestroyed = false;
        if (!m_refl->IsValidObject(outer) ||
            (m_refl->ReadBoolPropByName(outer, L"bActorIsBeingDestroyed", actorBeingDestroyed) && actorBeingDestroyed))
        {
            pruneMap(sp);
            return true;
        }
    }
    bool seqChecked = false;
    if (!HasBoundSequenceOnGt(sp, seqChecked) && seqChecked) {
        pruneMap(sp);
        return true;
    }
    void* fnStart = m_cached.fnSeqGetStartTime ? m_cached.fnSeqGetStartTime : m_refl->FindFunctionByName(sp, L"GetStartTime");
    void* fnEnd   = m_cached.fnSeqGetEndTime   ? m_cached.fnSeqGetEndTime   : m_refl->FindFunctionByName(sp, L"GetEndTime");
    int32_t preS = 0, preE = 0;
    float preSubS = 0.0f, preSubE = 0.0f;
    if (fnStart && fnEnd &&
        ReadPlayerQualifiedTime(sp, fnStart, preS, preSubS) &&
        ReadPlayerQualifiedTime(sp, fnEnd, preE, preSubE) &&
        preS == 0 && preE == 0)
    {
        bool playChecked = false;
        const bool playing = IsSequencePlayingOnGt(sp, playChecked);
        if (playChecked && !playing) {
            pruneMap(sp);
            return true;
        }
    }
    return false;
}

std::wstring CameraSequencerController::ResolveSequenceMatchNameOnGt(void* seqPlayer) const {
    if (!m_refl || !seqPlayer) return {};
    std::wstring nm = m_refl->GetObjectFullName(seqPlayer);
    auto appendAssetUnique = [&](void* assetObj) {
        if (!m_refl->IsValidObject(assetObj)) return;
        const std::wstring assetNm = m_refl->GetObjectFullName(assetObj);
        if (!assetNm.empty() && !ContainsCaseInsensitiveW(nm, assetNm)) {
            nm += L" ";
            nm += assetNm;
        }
    };
    for (size_t i = m_createdSeqMap.size(); i > 0; --i) {
        const auto& entry = m_createdSeqMap[i - 1];
        if (m_refl->ResolveWeak(entry.player) == seqPlayer) {
            if (!entry.matchName.empty() && !ContainsCaseInsensitiveW(nm, entry.matchName)) {
                nm += L" ";
                nm += entry.matchName;
            }
            break;
        }
    }
    appendAssetUnique(m_refl->ReadObjectPropByName(seqPlayer, L"Sequence"));
    appendAssetUnique(m_refl->ReadObjectPropByName(seqPlayer, L"LevelSequenceAsset"));

    // Fallback to `UMovieSceneSequencePlayer:GetSequence()` (works in UE 5.4 Shipping where Sequence/LevelSequenceAsset
    // properties are stripped/inaccessible or when players were initialized directly without `CreateLevelSequencePlayer`).
    bool dummyGetSeqCalled = false;
    appendAssetUnique(GetBoundSequenceObjectOnGt(seqPlayer, dummyGetSeqCalled));
    if (void* outerActor = m_refl->GetOuterObject(seqPlayer); m_refl->IsValidObject(outerActor)) {
        appendAssetUnique(m_refl->ReadObjectPropByName(outerActor, L"LevelSequenceAsset"));
    }
    return nm;
}

void CameraSequencerController::OnProcessEventPreFast(void* obj, void* uFn, void* parms) {
    const uint32_t mask = m_activeMask.load(std::memory_order_acquire);
    if (mask == 0 || !uFn || tl_inCamSeqDispatch || !m_refl) return;
    if (m_refl->HasProcessEventPostHookSupport()) {
        if (tl_peActiveFrames.size() >= 16) {
            tl_peActiveFrames.erase(tl_peActiveFrames.begin());
        }
        tl_peActiveFrames.push_back({ obj, uFn, parms });
    }
    HandleCamSeqPreEventOnGt(obj, uFn, parms);
}

void CameraSequencerController::OnScriptFunctionPreFast(void* obj, void* uFn, void* parms) {
    const uint32_t mask = m_activeMask.load(std::memory_order_acquire);
    if (mask == 0 || !uFn || tl_inCamSeqDispatch || !m_refl) return;
    for (size_t i = tl_peActiveFrames.size(); i > 0; --i) {
        if (tl_peActiveFrames[i - 1].obj == obj && tl_peActiveFrames[i - 1].uFn == uFn) {
            return; // Enclosing ProcessEventPre already handled this invocation
        }
    }
    HandleCamSeqPreEventOnGt(obj, uFn, parms);
}

void CameraSequencerController::HandleCamSeqPreEventOnGt(void* obj, void* uFn, void* parms) {
    const uint32_t mask = m_activeMask.load(std::memory_order_acquire);
    if (mask == 0 || !uFn || tl_inCamSeqDispatch || !m_refl) return;

    ScopedGtOpDepth depth(*this);
    if (ShouldAbortCurrentGtOp()) return;

    CameraLayerState* lay = ActiveCamLayer();
    // Strictly O(1) UFunction* pointer equality comparisons — ZERO strings on non-matching calls!
    if ((mask & kMaskAntiCut) && lay && lay->antiCutActive && uFn == m_cached.fnSetViewTargetWithBlend) {
        void* lockedCam = m_refl->ResolveWeak(lay->lockedCam);
        void* lockedPc  = m_refl->ResolveWeak(lay->lockedPc);
        if (m_refl->IsValidObject(lockedCam) && (!m_refl->IsValidObject(lockedPc) || obj == lockedPc) &&
            parms && m_cached.offVtNewViewTarget >= 0 && m_cached.propVtNewViewTarget)
        {
            uint8_t* pBase = static_cast<uint8_t*>(parms);
            void* reqTarget = m_refl->ReadObjectFromAddr(m_cached.propVtNewViewTarget, pBase + m_cached.offVtNewViewTarget);
            if (reqTarget != lockedCam) {
                if (m_refl->WriteObjectAtAddr(m_cached.propVtNewViewTarget, pBase + m_cached.offVtNewViewTarget, lockedCam)) {
                    if (m_cached.offVtBlendTime >= 0) {
                        WriteScalarToAddr(pBase + m_cached.offVtBlendTime, m_cached.sizeVtBlendTime, 0.0);
                    }
                    if (m_cached.offVtBlendFunc >= 0) {
                        WriteIntToAddr(pBase + m_cached.offVtBlendFunc, m_cached.sizeVtBlendFunc, 0);
                    }
                    if (m_cached.offVtBlendExp >= 0) {
                        WriteScalarToAddr(pBase + m_cached.offVtBlendExp, m_cached.sizeVtBlendExp, 0.0);
                    }
                    if (m_cached.propVtLockOutgoing) {
                        m_refl->WriteBoolInContainer(m_cached.propVtLockOutgoing, pBase, false);
                    }
                    ++m_antiCutSuppressedCount;
                    UpdatePublishedStatusSnapshot();
                }
            }
        }
        return;
    }

    if ((mask & kMaskAntiCut) && lay && lay->antiCutActive && uFn == m_cached.fnSeqSetDisableCameraCuts) {
        if (parms && m_cached.propDisableCutsBool) {
            bool reqDis = true;
            if (m_refl->ReadBoolFromContainer(m_cached.propDisableCutsBool, parms, reqDis) && !reqDis) {
                if (m_refl->WriteBoolInContainer(m_cached.propDisableCutsBool, parms, true)) {
                    ++m_antiCutSuppressedCount;
                    UpdatePublishedStatusSnapshot();
                }
            }
        }
        return;
    }

    if (uFn == m_cached.fnSeqPlay || uFn == m_cached.fnSeqPlayLooping || uFn == m_cached.fnSeqPlayTo) {
        ScopedCamSeqDispatchGuard guard;
        if (!m_refl->IsValidObject(obj)) return;
        std::wstring spName;
        if ((mask & kMaskAntiCut) && lay && lay->antiCutActive) {
            ForceDisableCutsForPlayerOnGt(obj, lay->scope, lay->sessionId);
            if (ShouldAbortCurrentGtOp()) return;
            PinViewTargetOnGt(m_refl->ResolveWeak(lay->lockedPc), m_refl->ResolveWeak(lay->lockedCam));
            if (ShouldAbortCurrentGtOp()) return;
        }
        if ((mask & kMaskTriggerOnNewSeqPlay) && lay && !lay->timelineTriggered) {
            spName = ResolveSequenceMatchNameOnGt(obj);
            if (lay->spec.sequenceFilter.empty() ||
                ContainsCaseInsensitiveW(spName, Utf8ToWideStr(lay->spec.sequenceFilter)))
            {
                lay->timelineTriggered       = true;
                lay->holdElapsedZeroThisTick = true;
                lay->timelineElapsedSec      = 0.0;
                ++m_triggerFiredCount;
                ApplyFollowPoseOnGt(0.0);
                if (ShouldAbortCurrentGtOp()) return;
                RefreshActiveMaskAndHooksOnGt();
                UpdatePublishedStatusSnapshot();
            }
        }
        const auto& rules = ActiveSeqRules();
        if ((mask & kMaskAutoApplySeqRanges) && !rules.empty()) {
            if (spName.empty()) spName = ResolveSequenceMatchNameOnGt(obj);
            const UndoScope sScope = ActiveSeqScope();
            const uint64_t  sSid   = ActiveSeqSessionId();
            for (const auto& rule : rules) {
                if (rule.onNewPlay && (rule.filter.empty() || rule.filter == "*" ||
                    ContainsCaseInsensitiveW(spName, Utf8ToWideStr(rule.filter))))
                {
                    AppliedRangeReadback rb{};
                    const bool ok = ApplySinglePlayerRangeOnGt(obj, spName, rule, sScope, sSid, rb);
                    AppendReadback(rb);
                    if (!ok && !rb.error.empty()) m_lastError = rb.error;
                    if (ShouldAbortCurrentGtOp()) return;
                }
            }
            UpdatePublishedStatusSnapshot();
        }
    }
}

void CameraSequencerController::OnProcessEventPostFast(void* obj, void* uFn, void* parms) {
    if (tl_inCamSeqDispatch) return;
    if (!tl_peActiveFrames.empty()) {
        for (size_t i = tl_peActiveFrames.size(); i > 0; --i) {
            if (tl_peActiveFrames[i - 1].obj == obj && tl_peActiveFrames[i - 1].uFn == uFn) {
                tl_peActiveFrames.erase(tl_peActiveFrames.begin() + static_cast<ptrdiff_t>(i - 1));
                break;
            }
        }
    }
    HandleCamSeqPostEventOnGt(obj, uFn, parms, nullptr);
}

void CameraSequencerController::OnScriptFunctionPostFast(void* obj, void* uFn, void* parms, void* resultPtr) {
    const uint32_t mask = m_activeMask.load(std::memory_order_acquire);
    if (mask == 0 || !uFn || tl_inCamSeqDispatch || !m_refl) return;
    for (size_t i = tl_peActiveFrames.size(); i > 0; --i) {
        if (tl_peActiveFrames[i - 1].obj == obj && tl_peActiveFrames[i - 1].uFn == uFn) {
            return; // Enclosing ProcessEventPost handles this invocation
        }
    }
    HandleCamSeqPostEventOnGt(obj, uFn, parms, resultPtr);
}

void CameraSequencerController::HandleCamSeqPostEventOnGt(void* obj, void* uFn, void* parms, void* resultPtr) {
    const uint32_t mask = m_activeMask.load(std::memory_order_acquire);
    if (mask == 0 || !uFn || tl_inCamSeqDispatch || !m_refl) return;

    ScopedGtOpDepth depth(*this);
    if (ShouldAbortCurrentGtOp()) return;

    CameraLayerState* lay = ActiveCamLayer();
    if ((mask & kMaskAntiCut) && lay && lay->antiCutActive && uFn == m_cached.fnSetViewTargetWithBlend) {
        void* lockedCam = m_refl->ResolveWeak(lay->lockedCam);
        void* lockedPc  = m_refl->ResolveWeak(lay->lockedPc);
        if (m_refl->IsValidObject(lockedCam) && m_refl->IsValidObject(lockedPc) && (!obj || obj == lockedPc)) {
            ScopedCamSeqDispatchGuard guard;
            PinViewTargetOnGt(lockedPc, lockedCam);
        }
        return;
    }

    // On CreateLevelSequencePlayer Post: record created player->asset mapping (used for sequence_filter matching
    // when Play/PlayLooping/PlayTo later fires), and proactively apply anti-cut if armed.
    // Do NOT trigger `on_new_level_sequence_play` or `on_new_play` range clamping before actual Play/PlayLooping/PlayTo!
    if (uFn == m_cached.fnCreateLevelSequencePlayer && m_cached.propCreateSeqRet) {
        ScopedCamSeqDispatchGuard guard;
        void* newPlayer = nullptr;
        if (resultPtr) {
            newPlayer = m_refl->ReadObjectFromAddr(m_cached.propCreateSeqRet, resultPtr);
        }
        if (!m_refl->IsValidObject(newPlayer) && parms && m_cached.offCreateSeqRet >= 0) {
            newPlayer = m_refl->ReadObjectFromAddr(
                m_cached.propCreateSeqRet, static_cast<const uint8_t*>(parms) + m_cached.offCreateSeqRet);
        }
        if (!m_refl->IsValidObject(newPlayer)) return;
        if (parms && m_cached.propCreateSeqAsset && m_cached.offCreateSeqAsset >= 0) {
            void* assetObj = m_refl->ReadObjectFromAddr(
                m_cached.propCreateSeqAsset, static_cast<const uint8_t*>(parms) + m_cached.offCreateSeqAsset);
            if (m_refl->IsValidObject(assetObj)) {
                const std::wstring assetNm = m_refl->GetObjectFullName(assetObj);
                m_createdSeqMap.erase(
                    std::remove_if(m_createdSeqMap.begin(), m_createdSeqMap.end(),
                        [&](const CreatedSeqEntry& e) {
                            void* p = m_refl->ResolveWeak(e.player);
                            return !p || !m_refl->IsValidObject(p) || p == newPlayer;
                        }),
                    m_createdSeqMap.end());
                if (m_createdSeqMap.size() >= 64) {
                    m_createdSeqMap.erase(m_createdSeqMap.begin());
                }
                m_createdSeqMap.push_back({ m_refl->MakeWeak(newPlayer), assetNm });
            }
        }
        if ((mask & kMaskAntiCut) && lay && lay->antiCutActive) {
            ForceDisableCutsForPlayerOnGt(newPlayer, lay->scope, lay->sessionId);
            if (ShouldAbortCurrentGtOp()) return;
            PinViewTargetOnGt(m_refl->ResolveWeak(lay->lockedPc), m_refl->ResolveWeak(lay->lockedCam));
            if (!ShouldAbortCurrentGtOp()) UpdatePublishedStatusSnapshot();
        }
    }
}

void CameraSequencerController::NotifyCaptureStartedOnGameThread(uint64_t sessionId) {
    if (ShouldAbortCurrentGtOp()) return;
    ScopedGtOpDepth depth(*this);
    CameraLayerState* lay = ActiveCamLayer();
    if (!lay || !lay->active) return;
    if (lay->scope == UndoScope::Session && lay->sessionId != sessionId) return;
    if (lay->spec.trigger == TriggerSource::OnCaptureStart && !lay->timelineTriggered) {
        ScopedCamSeqDispatchGuard guard;
        lay->timelineTriggered       = true;
        lay->holdElapsedZeroThisTick = true;
        lay->timelineElapsedSec      = 0.0;
        ++m_triggerFiredCount;
        ApplyFollowPoseOnGt(0.0);
        if (!ShouldAbortCurrentGtOp()) {
            RefreshActiveMaskAndHooksOnGt();
            UpdatePublishedStatusSnapshot();
        }
    }
}

void CameraSequencerController::NotifyCaptureStartedAsync(uint64_t sessionId) {
    GtCommand cmd{};
    cmd.kind      = GtCommand::Kind::NotifyCaptureStart;
    cmd.sessionId = sessionId;
    std::lock_guard lock(m_queueMu);
    if (!m_refl) return;
    m_cmdQueue.push_back(std::move(cmd));
    m_hasPendingCmds.store(true, std::memory_order_release);
}

bool CameraSequencerController::ApplyPendingSessionOnGameThread(uint64_t sessionId, uint64_t worldGen, std::string& outErr) {
    outErr.clear();
    m_executingGtCommands.store(true, std::memory_order_release);
    bool succeeded = false;
    struct ExecGuard {
        CameraSequencerController& ctl;
        bool&                      ok;
        ~ExecGuard() {
            ctl.m_executingGtCommands.store(false, std::memory_order_release);
            if (!ok && ctl.m_hookHost && !ctl.WantsPeHooks()) {
                ctl.m_hookHost->NotifyCamSeqHooksIdleChanged();
            }
        }
    } eg{ *this, succeeded };

    PendingSessionCfg cfg{};
    bool found = false;
    {
        std::lock_guard lock(m_queueMu);
        for (size_t i = 0; i < m_pendingSessions.size(); ++i) {
            if (m_pendingSessions[i].sessionId == sessionId) {
                cfg = std::move(m_pendingSessions[i]);
                m_pendingSessions.erase(m_pendingSessions.begin() + static_cast<ptrdiff_t>(i));
                m_pendingSessionCount.store(static_cast<uint32_t>(m_pendingSessions.size()), std::memory_order_release);
                found = true;
                break;
            }
        }
    }
    if (!found) {
        succeeded = true;
        return true;
    }
    if (!m_refl) {
        outErr = "reflection_not_attached";
        return false;
    }

    ScopedGtOpDepth depth(*this);
    RefreshCachesOnGt(worldGen + m_localWorldGen,
                      !cfg.cameraCtlJson.empty() || ActiveCamLayer() || HasPendingOrDeferredUndo(),
                      !cfg.seqRangesJson.empty() || !ActiveSeqRules().empty() || HasPendingOrDeferredUndo());
    if (ShouldAbortCurrentGtOp()) { outErr = "mod_unloading"; return false; }

    if (!cfg.cameraCtlJson.empty()) {
        CameraSpec spec{};
        if (!ParseCameraSpec(cfg.cameraCtlJson, spec, outErr) ||
            !ApplyCameraCtlOnGt(spec, UndoScope::Session, sessionId, outErr))
        {
            return false;
        }
    }
    if (!cfg.seqRangesJson.empty()) {
        std::vector<SeqRangeRule> rules;
        if (!ParseSeqRangesSpec(cfg.seqRangesJson, rules, outErr) ||
            !ApplySeqRangesOnGt(rules, UndoScope::Session, sessionId, outErr))
        {
            if (!cfg.cameraCtlJson.empty()) {
                RestoreScopeOnGt(UndoScope::Session, sessionId, false, true);
            }
            return false;
        }
    }
    if (m_wantPeHooks.load(std::memory_order_acquire) && m_hookHost) {
        m_hookHost->SyncCamSeqScriptHooksOnGameThread();
    }
    succeeded = true;
    UpdatePublishedStatusSnapshot();
    return true;
}

bool CameraSequencerController::ExecuteCommandOnGt(const GtCommand& cmd, std::string& outJson) {
    std::string err;
    switch (cmd.kind) {
        case GtCommand::Kind::ApplyCamera: {
            CameraSpec spec{};
            if (!ParseCameraSpec(cmd.payloadJson, spec, err) ||
                !ApplyCameraCtlOnGt(spec, cmd.scope, cmd.sessionId, err))
            {
                m_lastError = err;
                UpdatePublishedStatusSnapshot();
                outJson = std::string("{\"ok\":false,\"error\":\"") + MiniJsonEscape(err) + "\"}";
                return false;
            }
            if (m_wantPeHooks.load(std::memory_order_acquire) && m_hookHost) {
                m_hookHost->SyncCamSeqScriptHooksOnGameThread();
            }
            m_lastError.clear();
            outJson = BuildStatusJsonLocked();
            return true;
        }
        case GtCommand::Kind::ApplySeqRanges: {
            std::vector<SeqRangeRule> rules;
            if (!ParseSeqRangesSpec(cmd.payloadJson, rules, err) ||
                !ApplySeqRangesOnGt(rules, cmd.scope, cmd.sessionId, err))
            {
                m_lastError = err;
                UpdatePublishedStatusSnapshot();
                outJson = std::string("{\"ok\":false,\"error\":\"") + MiniJsonEscape(err) + "\"}";
                return false;
            }
            if (m_wantPeHooks.load(std::memory_order_acquire) && m_hookHost) {
                m_hookHost->SyncCamSeqScriptHooksOnGameThread();
            }
            m_lastError.clear();
            outJson = BuildStatusJsonLocked();
            return true;
        }
        case GtCommand::Kind::TriggerTimeline: {
            CameraLayerState* lay = ActiveCamLayer();
            if (!lay || !lay->active) {
                outJson = R"({"ok":false,"error":"camera_ctl_not_armed"})";
                return false;
            }
            ScopedCamSeqDispatchGuard guard;
            lay->timelineTriggered       = true;
            lay->holdElapsedZeroThisTick = true;
            lay->timelineElapsedSec      = 0.0;
            ++m_triggerFiredCount;
            ApplyFollowPoseOnGt(0.0);
            RefreshActiveMaskAndHooksOnGt();
            UpdatePublishedStatusSnapshot();
            outJson = BuildStatusJsonLocked();
            return true;
        }
        case GtCommand::Kind::RestoreCamera: {
            const bool ok = RestoreScopeOnGt(UndoScope::Persistent, 0, false, true);
            outJson = BuildStatusJsonLocked();
            if (!ok) {
                outJson = R"({"ok":false,"error":"camera_restore_incomplete"})";
            }
            return ok;
        }
        case GtCommand::Kind::RestoreAll: {
            const bool okS = RestoreScopeOnGt(UndoScope::Session, 0, true, true, false, 0);
            bool okAll = okS;
            if (okS) {
                const uint64_t engSeq = m_hookHost ? m_hookHost->GetEngineGtActiveApplySeq() : 0;
                if (engSeq > 0) {
                    const bool okPTop = RestoreScopeOnGt(UndoScope::Persistent, 0, true, true, false, engSeq + 1);
                    const bool okE    = okPTop ? (m_hookHost ? m_hookHost->RestoreEngineGtSyncOnGameThread() : true) : false;
                    const bool okPBot = okE ? RestoreScopeOnGt(UndoScope::Persistent, 0, true, true, false, 0) : false;
                    okAll = okPTop && okE && okPBot;
                } else {
                    const bool okP = RestoreScopeOnGt(UndoScope::Persistent, 0, true, true, false, 0);
                    const bool okE = (okP && m_hookHost) ? m_hookHost->RestoreEngineGtSyncOnGameThread() : true;
                    okAll = okP && okE;
                }
            }
            if (m_hookHost) {
                m_hookHost->OnCamSeqRestoreAllExecuted();
            }
            outJson = BuildStatusJsonLocked();
            if (!okAll) {
                outJson = R"({"ok":false,"error":"restore_all_incomplete"})";
            }
            return okAll;
        }
        case GtCommand::Kind::RestoreScope: {
            const bool ok = RestoreScopeOnGt(cmd.scope, cmd.sessionId, true, true);
            outJson = BuildStatusJsonLocked();
            if (!ok) {
                outJson = R"({"ok":false,"error":"restore_scope_incomplete"})";
            }
            return ok;
        }
        case GtCommand::Kind::NotifyCaptureStart: {
            NotifyCaptureStartedOnGameThread(cmd.sessionId);
            outJson = BuildStatusJsonLocked();
            return true;
        }
    }
    outJson = R"({"ok":false,"error":"unknown_command"})";
    return false;
}

void CameraSequencerController::OnGameThreadTick(uint64_t worldGen, bool authoritativeFrameTick, double nowClockSec) {
    if (!HasActiveWork() || !m_refl) return;
    ScopedGtOpDepth depth(*this);
    if (ShouldAbortCurrentGtOp()) return;

    m_followClockSec = nowClockSec;
    if (authoritativeFrameTick) ++m_followFrame;

    // Repeated PE with a stable, already sampled camera needs no controller
    // enumeration or status serialization. Still service cut protection.
    if (!authoritativeFrameTick && !m_hasPendingCmds.load(std::memory_order_acquire) &&
        m_deferredUndo.empty() && m_cached.worldGen == worldGen + m_localWorldGen) {
        auto* layer = ActiveCamLayer();
        // Creation and Play remain handled by their own pre/post hooks.
        if (!layer && !ActiveSeqRules().empty() && nowClockSec < m_nextPcProbeSec &&
            m_pendingSessionCount.load(std::memory_order_acquire) == 0) return;
        if (layer && layer->hasSmoothedPose && !layer->holdElapsedZeroThisTick) {
            ScopedCamSeqDispatchGuard guard;
            void* pc = m_refl->ResolveWeak(layer->lockedPc);
            void* world = m_refl->ResolveWeak(m_lastObservedWorld);
            if (m_refl->IsValidObject(pc) && m_refl->IsValidObject(world) && m_refl->GetWorldOf(pc) == world) {
                if (!ShouldAbortCurrentGtOp() && layer->antiCutActive) {
                    PinViewTargetOnGt(pc, m_refl->ResolveWeak(layer->lockedCam));
                }
                return;
            }
            if (ShouldAbortCurrentGtOp()) return;
        }
    }

    // A pure restore still executes the engine LIFO and acknowledgement below.
    bool idleRestore = false;
    if (!ActiveCamLayer() && m_persistentSeqRules.empty() && m_sessionSeqRules.empty() &&
        m_undoStack.empty() && m_deferredUndo.empty() && !m_pendingSessionCount.load(std::memory_order_acquire) &&
        (!m_hookHost || !m_hookHost->HasRegisteredCamSeqHooks())) {
        std::lock_guard lock(m_queueMu);
        idleRestore = m_cmdQueue.size() == 1 && m_cmdQueue.front().kind == GtCommand::Kind::RestoreAll;
    }
    const bool refresh = m_hasPendingCmds.load(std::memory_order_acquire) || !m_deferredUndo.empty() ||
                         m_cached.worldGen != worldGen + m_localWorldGen || nowClockSec >= m_nextPcProbeSec;
    void* curPc = nullptr;
    if (!idleRestore) {
        if (!refresh && !m_tickPc.IsNull()) {
            void* cached = m_refl->ResolveWeak(m_tickPc);
            void* world = m_refl->ResolveWeak(m_lastObservedWorld);
            if (m_refl->IsValidObject(cached) && m_refl->IsValidObject(world) && m_refl->GetWorldOf(cached) == world)
                curPc = cached;
        }
        // Periodically check for a still-live PC superseded by a new local player.
        if (!curPc && (refresh || !m_tickPc.IsNull())) {
            curPc = m_refl->FindPlayerController0(nullptr);
            if (ShouldAbortCurrentGtOp()) return;
            void* world = curPc ? m_refl->GetWorldOf(curPc) : nullptr;
            m_tickPc = world ? m_refl->MakeWeak(curPc) : WeakObjectHandle{};
            m_nextPcProbeSec = nowClockSec + (world ? 0.25 : 0.05);
        }
    }
    if (ShouldAbortCurrentGtOp()) return;
    void* curWorld = curPc ? m_refl->GetWorldOf(curPc) : nullptr;
    WeakObjectHandle curW = curWorld ? m_refl->MakeWeak(curWorld) : WeakObjectHandle{};
    if (!curW.IsNull() && curW != m_lastObservedWorld) {
        const bool isTravel = !m_lastObservedWorld.IsNull();
        if (isTravel) {
            ++m_localWorldGen;
        }
        m_lastObservedWorld = curW;
        if (isTravel) {
            HandleWorldTravelOnGt(curWorld);
            if (ShouldAbortCurrentGtOp()) return;
        }
    }
    const uint64_t effectiveGen = worldGen + m_localWorldGen;
    if (!idleRestore) {
        const bool undo = !m_deferredUndo.empty() || (!m_undoStack.empty() && !ActiveCamLayer() && ActiveSeqRules().empty());
        RefreshCachesOnGt(effectiveGen, ActiveCamLayer() || undo, !ActiveSeqRules().empty() || undo);
    }
    if (ShouldAbortCurrentGtOp()) return;

    FlushDeferredUndoOnGt();
    if (ShouldAbortCurrentGtOp()) return;

    m_executingGtCommands.store(true, std::memory_order_release);
    std::deque<GtCommand> pending;
    {
        std::lock_guard lock(m_queueMu);
        pending.swap(m_cmdQueue);
    }

    bool skippedAbandonedCmd = false;
    for (auto& cmd : pending) {
        if (cmd.waiter) {
            std::lock_guard wlock(cmd.waiter->mu);
            if (cmd.waiter->abandoned) {
                skippedAbandonedCmd = true;
                continue;
            }
            cmd.waiter->started = true;
        }
        std::string resp;
        if (cmd.kind == GtCommand::Kind::ApplyCamera || cmd.kind == GtCommand::Kind::ApplySeqRanges) {
            RefreshCachesOnGt(worldGen + m_localWorldGen, cmd.kind == GtCommand::Kind::ApplyCamera,
                              cmd.kind == GtCommand::Kind::ApplySeqRanges);
        }
        bool ok = ExecuteCommandOnGt(cmd, resp);
        if (cmd.waiter) {
            std::lock_guard wlock(cmd.waiter->mu);
            cmd.waiter->ok       = ok;
            cmd.waiter->respJson = resp;
            cmd.waiter->done     = true;
            cmd.waiter->cv.notify_all();
        }
        if (ShouldAbortCurrentGtOp()) break;
    }

    {
        std::lock_guard lock(m_queueMu);
        m_hasPendingCmds.store(!m_cmdQueue.empty(), std::memory_order_release);
    }
    m_executingGtCommands.store(false, std::memory_order_release);
    if (!pending.empty() && m_hookHost && !WantsPeHooks()) {
        m_hookHost->NotifyCamSeqHooksIdleChanged();
    }
    if (ShouldAbortCurrentGtOp()) return;

    CameraLayerState* lay = ActiveCamLayer();
    if (lay && lay->active) {
        ScopedCamSeqDispatchGuard guard;
        const bool holdDtZero = lay->holdElapsedZeroThisTick;
        lay->holdElapsedZeroThisTick = false;
        double dt = 0.0;
        if (authoritativeFrameTick && !holdDtZero) {
            void* pc = m_refl->ResolveWeak(lay->lockedPc);
            void* world = m_refl->IsValidObject(pc) ? m_refl->GetWorldOf(pc) : nullptr;
            double tickFallback = (m_lastTickClockSec >= 0.0 && nowClockSec > m_lastTickClockSec)
                ? std::clamp(nowClockSec - m_lastTickClockSec, 0.0, 0.25)
                : (1.0 / 60.0);
            dt = m_refl->ReadWorldDeltaSecondsSec(world, tickFallback);
            m_lastTickClockSec = nowClockSec;
        } else if (authoritativeFrameTick) {
            m_lastTickClockSec = nowClockSec;
        }
        if (ShouldAbortCurrentGtOp()) return;
        // A duplicate PE is not an explicit reset. Keep the last filtered pose,
        // while still pinning the view target against external cuts below.
        if (authoritativeFrameTick || holdDtZero || !lay->hasSmoothedPose) {
            ApplyFollowPoseOnGt(dt);
        }
        if (ShouldAbortCurrentGtOp()) return;
        if (lay->antiCutActive) {
            PinViewTargetOnGt(m_refl->ResolveWeak(lay->lockedPc), m_refl->ResolveWeak(lay->lockedCam));
        }
        if (!ShouldAbortCurrentGtOp()) {
            UpdatePublishedStatusSnapshot();
        }
    }
}

std::string CameraSequencerController::HandleRpcCommand(const std::string& op, const std::string& jsonReq) {
    if (op == "camera_status") {
        return GetPublishedStatusJson();
    }

    GtCommand cmd{};
    if (op == "camera_ctl") {
        std::string err;
        CameraSpec parsed{};
        if (!ParseCameraSpec(jsonReq, parsed, err)) {
            return std::string("{\"ok\":false,\"error\":\"") + MiniJsonEscape(err) + "\"}";
        }
        if (parsed.mode == CameraMode::Keep) {
            return GetPublishedStatusJson();
        }
        cmd.kind        = GtCommand::Kind::ApplyCamera;
        cmd.scope       = UndoScope::Persistent;
        cmd.payloadJson = jsonReq;
    } else if (op == "sequence_ctl") {
        std::string err;
        std::vector<SeqRangeRule> parsed;
        if (!ParseSeqRangesSpec(jsonReq, parsed, err)) {
            return std::string("{\"ok\":false,\"error\":\"") + MiniJsonEscape(err) + "\"}";
        }
        cmd.kind        = GtCommand::Kind::ApplySeqRanges;
        cmd.scope       = UndoScope::Persistent;
        cmd.payloadJson = jsonReq;
    } else if (op == "trigger_timeline") {
        cmd.kind = GtCommand::Kind::TriggerTimeline;
    } else if (op == "restore_camera") {
        cmd.kind = GtCommand::Kind::RestoreCamera;
    } else if (op == "restore_all") {
        cmd.kind = GtCommand::Kind::RestoreAll;
    } else {
        return std::string("{\"ok\":false,\"error\":\"unsupported_op:") + MiniJsonEscape(op) + "\"}";
    }

    const bool armingNeeded = (cmd.kind == GtCommand::Kind::ApplyCamera || cmd.kind == GtCommand::Kind::ApplySeqRanges);
    if (armingNeeded && m_hookHost) {
        m_hookArmInFlight.fetch_add(1, std::memory_order_acq_rel);
        if (!m_hookHost->EnsureCamSeqHooksRegistered()) {
            m_hookArmInFlight.fetch_sub(1, std::memory_order_release);
            return R"({"ok":false,"error":"cam_seq_hook_registration_failed"})";
        }
    }

    JsonVal jv;
    MiniJsonParser parser(jsonReq);
    uint32_t waitMs = 3000;
    if (parser.Parse(jv) && jv.type == JsonVal::Type::Object) {
        if (const auto* av = jv.Get("async"); av && av->type == JsonVal::Type::Bool && av->boolVal) {
            waitMs = 0;
        }
        double n = 0.0;
        if (const auto* wv = jv.Get("wait_ms"); wv && wv->AsNumber(n)) {
            waitMs = (n <= 0.0) ? 0u : static_cast<uint32_t>(std::min(n, 30000.0));
        }
    }

    auto waiter = std::make_shared<Waiter>();
    cmd.waiter  = waiter;
    {
        std::lock_guard lock(m_queueMu);
        if (!m_refl) {
            if (armingNeeded && m_hookHost) {
                m_hookArmInFlight.fetch_sub(1, std::memory_order_release);
                m_hookHost->NotifyCamSeqHooksIdleChanged();
            }
            return R"({"ok":false,"error":"ue4ss_level2_reflection_unavailable"})";
        }
        m_cmdQueue.push_back(std::move(cmd));
        m_hasPendingCmds.store(true, std::memory_order_release);
    }
    if (armingNeeded && m_hookHost) {
        m_hookArmInFlight.fetch_sub(1, std::memory_order_release);
    }

    if (waitMs == 0) {
        return R"({"ok":true,"queued":true,"applied":false})";
    }

    std::unique_lock wlock(waiter->mu);
    if (!waiter->cv.wait_for(wlock, std::chrono::milliseconds(waitMs), [&]() { return waiter->done; })) {
        if (waiter->started) {
            waiter->cv.wait(wlock, [&]() { return waiter->done; });
            return waiter->respJson;
        }
        waiter->abandoned = true;
        wlock.unlock();
        {
            std::lock_guard qlock(m_queueMu);
            for (auto it = m_cmdQueue.begin(); it != m_cmdQueue.end();) {
                if (it->waiter == waiter) {
                    it = m_cmdQueue.erase(it);
                } else {
                    ++it;
                }
            }
            m_hasPendingCmds.store(!m_cmdQueue.empty(), std::memory_order_release);
        }
        if (m_hookHost && !WantsPeHooks()) {
            m_hookHost->NotifyCamSeqHooksIdleChanged();
        }
        return R"({"ok":false,"error":"gamethread_command_timeout"})";
    }
    return waiter->respJson;
}

bool CameraSequencerController::RequestRestoreScopeSync(UndoScope scope, uint64_t sessionId, uint32_t timeoutMs) {
    GtCommand cmd{};
    cmd.kind      = GtCommand::Kind::RestoreScope;
    cmd.scope     = scope;
    cmd.sessionId = sessionId;
    auto waiter   = std::make_shared<Waiter>();
    cmd.waiter    = waiter;
    {
        std::lock_guard lock(m_queueMu);
        if (!m_refl) return true;
        m_cmdQueue.push_back(std::move(cmd));
        m_hasPendingCmds.store(true, std::memory_order_release);
    }
    if (timeoutMs == 0) return false;
    std::unique_lock wlock(waiter->mu);
    return waiter->cv.wait_for(wlock, std::chrono::milliseconds(timeoutMs), [&]() { return waiter->done; }) && waiter->ok;
}

bool CameraSequencerController::RequestRestoreAllSync(uint32_t timeoutMs) {
    GtCommand cmd{};
    cmd.kind    = GtCommand::Kind::RestoreAll;
    auto waiter = std::make_shared<Waiter>();
    cmd.waiter  = waiter;
    {
        std::lock_guard lock(m_queueMu);
        if (!m_refl) return true;
        m_cmdQueue.push_back(std::move(cmd));
        m_hasPendingCmds.store(true, std::memory_order_release);
    }
    if (timeoutMs == 0) return false;
    std::unique_lock wlock(waiter->mu);
    return waiter->cv.wait_for(wlock, std::chrono::milliseconds(timeoutMs), [&]() { return waiter->done; }) && waiter->ok;
}

bool CameraSequencerController::RequestRestoreScopeOnGameThread(UndoScope scope, uint64_t sessionId) {
    if (!m_refl) return true;
    ScopedGtOpDepth depth(*this);
    if (ShouldAbortCurrentGtOp()) return false;
    const bool ok = RestoreScopeOnGt(scope, sessionId, true, true, true, 0);
    return ok && !ShouldAbortCurrentGtOp();
}

void CameraSequencerController::AppendReadback(AppliedRangeReadback rb) {
    // Diagnostics only. The separate undo stack retains every live baseline.
    constexpr size_t maxReadbacks = 64;
    if (m_lastRangeReadbacks.size() == maxReadbacks) m_lastRangeReadbacks.pop_front();
    m_lastRangeReadbacks.push_back(std::move(rb));
    m_readbacksDirty = true;
}

std::string CameraSequencerController::FormatPublishedStatusPrefix(const PublishedStatusData& s) {
    std::ostringstream oss;
    oss << "{\"ok\":true"
        << ",\"armed\":" << (s.armed ? "true" : "false")
        << ",\"session_camera_active\":" << (s.sessionCamActive ? "true" : "false")
        << ",\"persistent_camera_active\":" << (s.persistentCamActive ? "true" : "false")
        << ",\"anti_cut_active\":" << (s.antiCutActive ? "true" : "false")
        << ",\"sequence_ranges_active\":" << (s.seqRangesActive ? "true" : "false")
        << ",\"timeline_triggered\":" << (s.timelineTriggered ? "true" : "false")
        << ",\"timeline_elapsed_sec\":" << s.timelineElapsedSec
        << ",\"trigger_fired_count\":" << s.triggerFiredCount
        << ",\"anti_cut_suppressed_count\":" << s.antiCutSuppressedCount
        << ",\"undo_stack_depth\":" << s.undoStackDepth
        << ",\"deferred_undo_depth\":" << s.deferredUndoDepth
        << ",\"pe_hook_mask\":" << s.peHookMask
        << ",\"want_pe_hooks\":" << (s.wantPeHooks ? "true" : "false")
        << ",\"vec_size_bytes\":" << s.vecSizeBytes
        << ",\"set_frame_range_arg_count\":" << s.setRangeArgCount
        << ",\"has_process_event_post_hook\":" << (s.hasPePostHook ? "true" : "false")
        << ",\"last_error\":\"" << MiniJsonEscape(s.lastError) << "\""
        << ",\"sequence_readbacks\":[";
    return oss.str();
}

std::string CameraSequencerController::BuildStatusJsonLocked(bool includeReadbacks) const {
    const CameraLayerState* lay = ActiveCamLayer();
    PublishedStatusData s{};
    s.armed                  = (lay && lay->active);
    s.sessionCamActive       = m_sessionCam.active;
    s.persistentCamActive    = m_persistentCam.active;
    s.antiCutActive          = (lay && lay->antiCutActive);
    s.seqRangesActive        = !ActiveSeqRules().empty();
    s.timelineTriggered      = (lay && lay->timelineTriggered);
    s.timelineElapsedSec     = lay ? lay->timelineElapsedSec : 0.0;
    s.triggerFiredCount      = m_triggerFiredCount;
    s.antiCutSuppressedCount = m_antiCutSuppressedCount;
    s.undoStackDepth         = m_undoStack.size();
    s.deferredUndoDepth      = m_deferredUndo.size();
    s.peHookMask             = m_activeMask.load(std::memory_order_acquire);
    s.wantPeHooks            = m_wantPeHooks.load(std::memory_order_acquire);
    s.vecSizeBytes           = m_layouts.vec.totalSize;
    s.setRangeArgCount       = m_cached.setRangeArgCount;
    s.hasPePostHook          = (m_refl && m_refl->HasProcessEventPostHookSupport());
    s.lastError              = m_lastError;
    std::string out = FormatPublishedStatusPrefix(s);
    if (includeReadbacks) out += BuildReadbacksJson();
    return out;
}

std::string CameraSequencerController::GetPublishedStatusJson() const {
    std::lock_guard lock(m_statusMu);
    if (!m_hasPublishedSnapshot) {
        return m_publishedStatusJson + m_publishedReadbacksJson;
    }
    if (m_cachedStatusSeq != m_publishedStatusSeq) {
        m_publishedStatusJson = FormatPublishedStatusPrefix(m_publishedStatusData);
        m_cachedStatusSeq     = m_publishedStatusSeq;
    }
    return m_publishedStatusJson + m_publishedReadbacksJson;
}

std::string CameraSequencerController::BuildReadbacksJson() const {
    std::ostringstream oss;
    for (size_t i = 0; i < m_lastRangeReadbacks.size(); ++i) {
        const auto& rb = m_lastRangeReadbacks[i];
        if (i > 0) oss << ",";
        oss << "{\"player\":\"" << MiniJsonEscape(rb.playerName) << "\""
            << ",\"sequence\":\"" << MiniJsonEscape(rb.sequenceName) << "\""
            << ",\"requested_start\":" << rb.requestedStart
            << ",\"requested_duration\":" << rb.requestedDuration
            << ",\"actual_start\":" << rb.actualStart
            << ",\"actual_current\":" << rb.actualCurrent
            << ",\"actual_end\":" << rb.actualEnd
            << ",\"param_count_used\":" << rb.paramCountUsed
            << ",\"verified\":" << (rb.verified ? "true" : "false")
            << ",\"error\":\"" << MiniJsonEscape(rb.error) << "\"}";
    }
    oss << "]}";
    return oss.str();
}

void CameraSequencerController::UpdatePublishedStatusSnapshot() {
    // Lazy JSON serialization (`PERF-08`): publish POD snapshot on GT ticks; serialize only on RPC read.
    const CameraLayerState* lay = ActiveCamLayer();
    std::string ranges;
    const bool needRanges = m_readbacksDirty;
    if (needRanges) ranges = BuildReadbacksJson();
    std::lock_guard lock(m_statusMu);
    m_publishedStatusData.armed                  = (lay && lay->active);
    m_publishedStatusData.sessionCamActive       = m_sessionCam.active;
    m_publishedStatusData.persistentCamActive    = m_persistentCam.active;
    m_publishedStatusData.antiCutActive          = (lay && lay->antiCutActive);
    m_publishedStatusData.seqRangesActive        = !ActiveSeqRules().empty();
    m_publishedStatusData.timelineTriggered      = (lay && lay->timelineTriggered);
    m_publishedStatusData.timelineElapsedSec     = lay ? lay->timelineElapsedSec : 0.0;
    m_publishedStatusData.triggerFiredCount      = m_triggerFiredCount;
    m_publishedStatusData.antiCutSuppressedCount = m_antiCutSuppressedCount;
    m_publishedStatusData.undoStackDepth         = m_undoStack.size();
    m_publishedStatusData.deferredUndoDepth      = m_deferredUndo.size();
    m_publishedStatusData.peHookMask             = m_activeMask.load(std::memory_order_acquire);
    m_publishedStatusData.wantPeHooks            = m_wantPeHooks.load(std::memory_order_acquire);
    m_publishedStatusData.vecSizeBytes           = m_layouts.vec.totalSize;
    m_publishedStatusData.setRangeArgCount       = m_cached.setRangeArgCount;
    m_publishedStatusData.hasPePostHook          = (m_refl && m_refl->HasProcessEventPostHookSupport());
    if (m_publishedStatusData.lastError != m_lastError) {
        m_publishedStatusData.lastError = m_lastError;
    }
    if (needRanges) {
        m_publishedReadbacksJson = std::move(ranges);
        m_readbacksDirty = false;
    }
    m_hasPublishedSnapshot = true;
    ++m_publishedStatusSeq;
}

} // namespace uecap
