#include "engine_gt_controller.h"
#include "mini_json.h"

#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace uecap {

namespace {

std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

bool EqualsIgnoreCaseAscii(const std::string& a, const std::string& b) {
    return ToLowerAscii(a) == ToLowerAscii(b);
}

std::string SetResModeSuffix(const std::string& normalized) {
    const auto lastDigit = normalized.find_last_of("0123456789");
    return lastDigit == std::string::npos ? std::string{} : normalized.substr(lastDigit + 1);
}

bool NormalizeSetResSpec(const std::string& raw, std::string& outCmd, const std::string& inheritedMode = {}) {
    size_t s = 0;
    while (s < raw.size() && (raw[s] == ' ' || raw[s] == '\t' || raw[s] == '\r' || raw[s] == '\n')) ++s;
    size_t e = raw.size();
    while (e > s && (raw[e - 1] == ' ' || raw[e - 1] == '\t' || raw[e - 1] == '\r' || raw[e - 1] == '\n')) --e;
    if (e <= s) return false;
    std::string tok = raw.substr(s, e - s);
    if (tok.size() >= 9 && EqualsIgnoreCaseAscii(tok.substr(0, 8), "r.setres") && (tok[8] == ' ' || tok[8] == '\t')) {
        size_t t2 = 8;
        while (t2 < tok.size() && (tok[t2] == ' ' || tok[t2] == '\t')) ++t2;
        tok = tok.substr(t2);
    }
    size_t i = 0;
    int w = 0, h = 0;
    while (i < tok.size() && tok[i] >= '0' && tok[i] <= '9') { w = w * 10 + (tok[i++] - '0'); if (w > 65536) return false; }
    if (w <= 0 || i >= tok.size() || (tok[i] != 'x' && tok[i] != 'X')) return false;
    ++i;
    while (i < tok.size() && tok[i] >= '0' && tok[i] <= '9') { h = h * 10 + (tok[i++] - '0'); if (h > 65536) return false; }
    if (h <= 0) return false;
    const std::string suf = i == tok.size() ? inheritedMode : ToLowerAscii(tok.substr(i));
    if (suf != "f" && suf != "wf" && suf != "w") return false;
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), "r.SetRes %dx%d%s", w, h, suf.c_str());
    outCmd = buf;
    return true;
}

std::wstring Utf8ToWide(const std::string& s) {
    std::wstring out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<wchar_t>(c));
    }
    return out;
}

std::string FormatCvarValue(double v) {
    if (!std::isfinite(v)) return "0";
    double rounded = std::round(v);
    if (std::fabs(v - rounded) < 1e-6 && std::fabs(rounded) < 1e12) {
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(rounded));
        return buf;
    }
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), "%.6g", v);
    return buf;
}

bool IsFrameGenCvar(const std::string& name) {
    std::string lc = ToLowerAscii(name);
    return lc.find("dlssg") != std::string::npos ||
           lc.find("fi.enabled") != std::string::npos ||
           lc.find("frameinterpolation") != std::string::npos ||
           lc.find("xefg") != std::string::npos ||
           lc.find("framegen") != std::string::npos;
}

bool IsClampingTolerantVendorCvar(const std::string& name) {
    if (IsFrameGenCvar(name)) return false;
    std::string lc = ToLowerAscii(name);
    auto starts = [&](const char* pfx) { return lc.rfind(pfx, 0) == 0; };
    return starts("r.ngx.") || starts("r.streamline.") || starts("r.fidelityfx.") ||
           starts("r.fsr") || starts("r.xess.") || starts("r.nis.") ||
           starts("r.tsr.history.") || starts("r.upscale.quality");
}

bool ParseWxH(const std::string& cmd, int& outW, int& outH) {
    for (size_t i = 0; i < cmd.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(cmd[i]))) continue;
        size_t j = i;
        while (j < cmd.size() && std::isdigit(static_cast<unsigned char>(cmd[j]))) ++j;
        if (j < cmd.size() && (cmd[j] == 'x' || cmd[j] == 'X') && j + 1 < cmd.size() &&
            std::isdigit(static_cast<unsigned char>(cmd[j + 1])))
        {
            size_t k = j + 1;
            while (k < cmd.size() && std::isdigit(static_cast<unsigned char>(cmd[k]))) ++k;
            int w = std::atoi(cmd.substr(i, j - i).c_str());
            int h = std::atoi(cmd.substr(j + 1, k - (j + 1)).c_str());
            if (w > 0 && h > 0) {
                outW = w;
                outH = h;
                return true;
            }
        }
        i = j;
    }
    return false;
}

double ParseTargetResPixels(const LiveCaptureStatusSnapshot& st, const std::string& setResCmd) {
    int rw = 0, rh = 0;
    if (!setResCmd.empty()) {
        ParseWxH(setResCmd, rw, rh);
    }
    if (rw <= 0 || rh <= 0) {
        rw = (st.swapchainWidth > 0) ? static_cast<int>(st.swapchainWidth) : 1920;
        rh = (st.swapchainHeight > 0) ? static_cast<int>(st.swapchainHeight) : 1080;
    }
    if (rw <= 0) rw = 1920;
    if (rh <= 0) rh = 1080;
    return static_cast<double>(rw) * static_cast<double>(rh);
}

double ComputeVramReserveMib(double capMib, double pixels) {
    const double frameMib = std::max(4.0, (pixels * 4.0) / (1024.0 * 1024.0));
    return std::max(frameMib * 8.0, capMib * 0.12);
}

} // namespace

RestoreIdleSignal::RestoreIdleSignal()
    : hEvt(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}

RestoreIdleSignal::~RestoreIdleSignal() {
    if (hEvt) {
        CloseHandle(static_cast<HANDLE>(hEvt));
        hEvt = nullptr;
    }
}

void EngineGtController::Attach(IEngineReflectionApi* refl, ICaptureHostSink* sink) {
    m_refl = refl;
    m_sink = sink;
}

void EngineGtController::Detach(IEngineReflectionApi* expectedOwner) {
    if (expectedOwner && m_refl != expectedOwner) return;
    m_frameContext = {};
    m_refl = nullptr;
    m_sink = nullptr;
}

void EngineGtController::MergeSavedIntoDeferredLockedOnGt() {
    if (!m_hasSavedState) return;
    EngineOverrideState st = std::move(m_savedState);
    m_savedState    = EngineOverrideState{};
    m_hasSavedState = false;
    if (!m_hasDeferredRestore) {
        m_deferredRestore    = std::move(st);
        m_hasDeferredRestore = true;
    } else {
        if (st.hadGe && !m_deferredRestore.hadGe) {
            m_deferredRestore.hadGe              = true;
            m_deferredRestore.bUseFixedFrameRate = st.bUseFixedFrameRate;
            m_deferredRestore.fixedFrameRate     = st.fixedFrameRate;
        }
        if (st.hadTimeDilation && !m_deferredRestore.hadTimeDilation) {
            m_deferredRestore.hadTimeDilation   = true;
            m_deferredRestore.timeDilationWorld = st.timeDilationWorld;
            m_deferredRestore.origTimeDilation  = st.origTimeDilation;
        }
        for (const auto& [k, v] : st.origCvars) {
            if (m_deferredRestore.origCvars.find(k) == m_deferredRestore.origCvars.end()) {
                m_deferredRestore.origCvars[k] = v;
            }
        }
        for (const auto& [k, v] : st.origGusCvars) {
            if (m_deferredRestore.origGusCvars.find(k) == m_deferredRestore.origGusCvars.end()) {
                m_deferredRestore.origGusCvars[k] = v;
            }
        }
        if (!st.origResCmd.empty() && m_deferredRestore.origResCmd.empty()) {
            m_deferredRestore.origResCmd = st.origResCmd;
            m_deferredRestore.activeSetResCmd = st.activeSetResCmd;
            m_deferredRestore.resolutionRoute = st.resolutionRoute;
        }
        if (st.origGusDisplay.valid && !m_deferredRestore.origGusDisplay.valid) {
            m_deferredRestore.origGusDisplay = st.origGusDisplay;
        }
        if (st.tempWinW > 0 && st.tempWinH > 0 && m_deferredRestore.tempWinW == 0) {
            m_deferredRestore.tempWinW = st.tempWinW;
            m_deferredRestore.tempWinH = st.tempWinH;
        }
        if (st.origWinW > 0 && st.origWinH > 0 && m_deferredRestore.origWinW == 0) {
            m_deferredRestore.origWinW = st.origWinW;
            m_deferredRestore.origWinH = st.origWinH;
        }
        for (const auto& c : st.origCameraCuts) {
            m_deferredRestore.origCameraCuts.push_back(c);
        }
        if (!st.hud.IsNull() && m_deferredRestore.hud.IsNull()) {
            m_deferredRestore.hud           = st.hud;
            m_deferredRestore.wasHudVisible = st.wasHudVisible;
        }
        if (st.cameraFade.hadState && !m_deferredRestore.cameraFade.hadState) {
            m_deferredRestore.cameraFade = st.cameraFade;
        }
        if (st.applySeq > 0) {
            m_deferredRestore.applySeq = std::max(m_deferredRestore.applySeq, st.applySeq);
        }
    }
    if (!m_deferredRestore.HasPending()) {
        m_hasDeferredRestore = false;
        m_deferredRestore    = EngineOverrideState{};
    }
}

void EngineGtController::OnReflectionDetaching(IEngineReflectionApi* expectedOwner) {
    if (expectedOwner && m_refl != expectedOwner) return;
    MergeSavedIntoDeferredLockedOnGt();
    std::vector<std::shared_ptr<RestoreIdleSignal>> droppedDoneSigs;
    uint32_t droppedSyncGusCount = 0u;
    {
        std::lock_guard lock(m_queueMu);
        for (auto it = m_workQueue.begin(); it != m_workQueue.end(); ) {
            if (it->action != GtWorkItem::Action::Restore) {
                if (it->action == GtWorkItem::Action::SyncGusDisplay) {
                    ++droppedSyncGusCount;
                }
                if (it->doneSignal) droppedDoneSigs.push_back(it->doneSignal);
                it = m_workQueue.erase(it);
            } else {
                ++it;
            }
        }
        m_hasQueuedWorkAtomic.store(!m_workQueue.empty(), std::memory_order_release);
    }
    // F-P2-09: Promote guard & sync atomic flags BEFORE decrementing m_pendingSyncGusCount and
    // signaling dropped doneSignals, so concurrent waiters NEVER observe a transient non-pending gap!
    if (m_postRestoreGusGuard.snap.valid) {
        if ((!m_postRestoreGusGuard.lastWriteOk || droppedSyncGusCount > 0u) &&
            !m_unloadAbortCurrentGtOp && !m_deferredExitRestorePending)
        {
            PromotePostRestoreGusGuardToDeferredOnGt();
        }
        ClearPostRestoreGusGuard();
    }
    ResetPendingHandshakeState();
    m_lastStampKind     = StampKind::None;
    m_hasLastStamp      = false;
    m_lastStamp         = 0.0;
    m_lastStampWorld    = WeakObjectHandle{};
    m_worldTravelAnchor = false;
    m_lastObservedWorld = WeakObjectHandle{};
    m_frameContext = {};
    m_refl              = nullptr;
    SyncAtomicFlags();
    if (droppedSyncGusCount > 0u) {
        std::lock_guard lock(m_queueMu);
        const uint32_t cur = m_pendingSyncGusCount.load(std::memory_order_relaxed);
        m_pendingSyncGusCount.store(cur > droppedSyncGusCount ? (cur - droppedSyncGusCount) : 0u, std::memory_order_release);
    }
    SyncAtomicFlags();
    for (const auto& sig : droppedDoneSigs) {
        if (sig && sig->hEvt) SetEvent(static_cast<HANDLE>(sig->hEvt));
    }
}

std::shared_ptr<RestoreIdleSignal> EngineGtController::ArmRestoreIdleSignal() {
    auto sig = std::make_shared<RestoreIdleSignal>();
    if (!sig->hEvt) return nullptr;
    {
        std::lock_guard lock(m_queueMu);
        m_restoreSignals.push_back(sig);
    }
    if (!HasSavedOrDeferredState()) {
        SetEvent(static_cast<HANDLE>(sig->hEvt));
    }
    return sig;
}

void EngineGtController::ClearRestoreIdleSignal(const std::shared_ptr<RestoreIdleSignal>& sig) {
    std::lock_guard lock(m_queueMu);
    if (!sig) {
        m_restoreSignals.clear();
        return;
    }
    for (auto it = m_restoreSignals.begin(); it != m_restoreSignals.end(); ) {
        if (*it == sig) it = m_restoreSignals.erase(it);
        else ++it;
    }
}

void EngineGtController::SyncAtomicFlags() {
    const bool pending = m_hasSavedState || m_hasDeferredRestore ||
                         (m_postRestoreGusGuard.snap.valid && !m_postRestoreGusGuard.lastWriteOk) ||
                         (m_pendingSyncGusCount.load(std::memory_order_acquire) > 0u);
    m_hasSavedOrDeferredAtomic.store(pending, std::memory_order_release);
    m_worldGenAtomic.store(m_worldGen, std::memory_order_release);
    if (!pending) {
        std::vector<std::shared_ptr<RestoreIdleSignal>> sigs;
        {
            std::lock_guard lock(m_queueMu);
            sigs = m_restoreSignals;
        }
        for (const auto& sig : sigs) {
            if (sig && sig->hEvt) {
                SetEvent(static_cast<HANDLE>(sig->hEvt));
            }
        }
    }
}

void EngineGtController::ResetAllState() {
    std::vector<std::shared_ptr<RestoreIdleSignal>> oldSigs;
    {
        std::lock_guard lock(m_queueMu);
        for (const auto& item : m_workQueue) {
            if (item.doneSignal) oldSigs.push_back(item.doneSignal);
        }
        m_workQueue.clear();
        m_pendingSyncGusCount.store(0u, std::memory_order_release);
        m_hasQueuedWorkAtomic.store(false, std::memory_order_release);
        for (auto& s : m_restoreSignals) oldSigs.push_back(std::move(s));
        m_restoreSignals.clear();
    }
    for (const auto& sig : oldSigs) {
        if (sig && sig->hEvt) {
            SetEvent(static_cast<HANDLE>(sig->hEvt));
        }
    }
    m_forceImmediateDrain.store(false, std::memory_order_release);
    m_hasSavedState      = false;
    m_savedState         = EngineOverrideState{};
    m_hasDeferredRestore = false;
    m_deferredRestore    = EngineOverrideState{};
    ClearPostRestoreGusGuard();
    ResetPendingHandshakeState();
    m_lastStampKind      = StampKind::None;
    m_hasLastStamp       = false;
    m_lastStamp          = 0.0;
    m_lastStampWorld     = WeakObjectHandle{};
    m_worldTravelAnchor  = false;
    m_lastStepClockSec   = -1000.0;
    m_worldGen           = 1;
    m_lastObservedWorld  = WeakObjectHandle{};
    m_frameContext = {};
    ClearUserDisplayTakeover();
    if (m_gtOpDepth == 0) {
        m_deferredExitRestorePending = false;
        m_unloadAbortCurrentGtOp     = false;
    }
    SyncAtomicFlags();
}

void EngineGtController::RecordUserDisplayTakeover(uint64_t sessionId, const GusDisplaySnapshot& cur) {
    if (!cur.valid) return;
    std::lock_guard lock(m_queueMu);
    m_userDisplayTakeover.active    = true;
    m_userDisplayTakeover.resX      = (cur.resX > 0) ? static_cast<uint32_t>(cur.resX) : 0u;
    m_userDisplayTakeover.resY      = (cur.resY > 0) ? static_cast<uint32_t>(cur.resY) : 0u;
    m_userDisplayTakeover.mode      = cur.mode;
    m_userDisplayTakeover.sessionId = sessionId;
}

void EngineGtController::ClearUserDisplayTakeover() {
    std::lock_guard lock(m_queueMu);
    m_userDisplayTakeover = UserDisplayTakeover{};
}

EngineGtController::UserDisplayTakeover EngineGtController::ConsumeUserDisplayTakeover(uint64_t sessionId) {
    std::lock_guard lock(m_queueMu);
    UserDisplayTakeover out{};
    if (m_userDisplayTakeover.active &&
        (sessionId == 0 || m_userDisplayTakeover.sessionId == 0 || m_userDisplayTakeover.sessionId == sessionId))
    {
        out = m_userDisplayTakeover;
        m_userDisplayTakeover = UserDisplayTakeover{};
    }
    return out;
}

void EngineGtController::ClearPostRestoreGusGuard() {
    m_postRestoreGusGuard = PostRestoreGusGuard{};
    m_hasPostRestoreGusGuardAtomic.store(false, std::memory_order_release);
}

void EngineGtController::PromotePostRestoreGusGuardToDeferredOnGt() {
    if (!m_postRestoreGusGuard.snap.valid) return;
    m_deferredRestore.origGusDisplay = m_postRestoreGusGuard.snap;
    if (m_postRestoreGusGuard.tempW > 0 && m_postRestoreGusGuard.tempH > 0) {
        m_deferredRestore.tempWinW = m_postRestoreGusGuard.tempW;
        m_deferredRestore.tempWinH = m_postRestoreGusGuard.tempH;
    }
    if (m_postRestoreGusGuard.origW > 0 && m_postRestoreGusGuard.origH > 0) {
        m_deferredRestore.origWinW = m_postRestoreGusGuard.origW;
        m_deferredRestore.origWinH = m_postRestoreGusGuard.origH;
    }
    m_hasDeferredRestore = true;
}

namespace {
bool IsLiveGusUserThirdResolution(
    const GusDisplaySnapshot& cur,
    const GusDisplaySnapshot& saved,
    int tempW, int tempH,
    int origW, int origH) noexcept
{
    if (!cur.valid || !saved.valid) return false;
    const bool isSnap = (cur.resX == saved.resX && cur.resY == saved.resY);
    const bool isTemp = (tempW > 0 && tempH > 0 && cur.resX == tempW && cur.resY == tempH);
    const bool isOrig = (origW > 0 && origH > 0 && cur.resX == origW && cur.resY == origH);
    const bool hasSizeFilter = (tempW > 0 && tempH > 0) || (origW > 0 && origH > 0);
    return !isSnap && hasSizeFilter && !isTemp && !isOrig;
}
} // namespace

bool EngineGtController::SweepPostRestoreGusGuardOnce() {
    if (!m_postRestoreGusGuard.snap.valid || !m_refl || m_unloadAbortCurrentGtOp) return false;
    void* gusCdo = m_refl->FindGameUserSettingsCdo();
    if (!m_refl->IsValidObject(gusCdo)) {
        m_postRestoreGusGuard.lastWriteOk = false;
        SyncAtomicFlags();
        return true;
    }
    const auto& g = m_postRestoreGusGuard;
    // Check live GUS resolution first: if the user or game menu explicitly chose a third
    // resolution unrelated to our baseline, temporary capture size, or restored live size,
    // disarm immediately so we never overwrite a deliberate post-session menu edit.
    GusDisplaySnapshot cur{};
    if (m_refl->SnapshotGusDisplaySettings(gusCdo, cur) &&
        IsLiveGusUserThirdResolution(cur, g.snap, g.tempW, g.tempH, g.origW, g.origH))
    {
        RecordUserDisplayTakeover(m_activeRestoreSessionId ? m_activeRestoreSessionId : m_appliedSession, cur);
        ClearPostRestoreGusGuard();
        SyncAtomicFlags();
        return false;
    }
    bool writeOk = m_refl->RestoreGusDisplaySettings(gusCdo, g.snap);
    if (writeOk) {
        GusDisplaySnapshot rb{};
        // RestoreGusDisplaySettings uses viewportResizedOnly=true (leaves FullscreenMode untouched),
        // so readback verifies resolution & viewport-resized fields rather than FullscreenMode.
        if (!m_refl->SnapshotGusDisplaySettings(gusCdo, rb) || !rb.valid ||
            rb.resX != g.snap.resX || rb.resY != g.snap.resY)
        {
            writeOk = false;
        }
    }
    m_postRestoreGusGuard.lastWriteOk = writeOk;
    SyncAtomicFlags();
    return true;
}

EngineGtController::ScopedGtOpDepth::~ScopedGtOpDepth() {
    if (ctrl.m_gtOpDepth > 0) --ctrl.m_gtOpDepth;
    if (ctrl.m_gtOpDepth == 0 && ctrl.m_deferredExitRestorePending) {
        for (int pass = 0; pass < 2 && ctrl.m_deferredExitRestorePending; ++pass) {
            ctrl.m_deferredExitRestorePending = false;
            ctrl.m_unloadAbortCurrentGtOp     = false;
            ++ctrl.m_gtOpDepth;
            ctrl.ResetPendingHandshakeState();
            ctrl.MergeSavedIntoDeferredLockedOnGt();
            ctrl.FlushDeferredRestore();
            if (ctrl.m_postRestoreGusGuard.snap.valid) {
                const bool stillArmed = ctrl.SweepPostRestoreGusGuardOnce();
                if (stillArmed && !ctrl.m_postRestoreGusGuard.lastWriteOk) {
                    ctrl.PromotePostRestoreGusGuardToDeferredOnGt();
                }
                ctrl.ClearPostRestoreGusGuard();
            }
            ctrl.DrainPendingSyncGusOnGt();
            ctrl.SyncAtomicFlags();
            --ctrl.m_gtOpDepth;
        }
        ctrl.m_deferredExitRestorePending = false;
        ctrl.m_unloadAbortCurrentGtOp     = false;
    }
}

bool EngineGtController::RequestOrRunUnloadRestoreOnGameThread() {
    if (m_gtOpDepth > 0) {
        // Re-entrant synchronous unload fired from inside a reflection call while an outer GT operation
        // is active on the stack: abort outer work cleanly and run restore once outermost GT scope exits!
        m_deferredExitRestorePending = true;
        m_unloadAbortCurrentGtOp     = true;
        return false;
    }
    return RestoreEngineStateSyncOnGameThread();
}

void EngineGtController::ResetPendingHandshakeState() {
    m_appliedSession     = 0;
    m_hasPendingApply    = false;
    m_pendingApplyOpts   = ParsedEngineOptions{};
    m_pendingApplyTicks  = 0;
    m_hasPendingVerify   = false;
    m_activeVerify       = ActiveVerification{};
    m_pendingVerifyTicks = 0;
    m_skipConfirmTicks   = 0;
    m_lastVerifyReason.clear();
}

void EngineGtController::DrainPendingSyncGusOnGt() {
    std::vector<std::shared_ptr<RestoreIdleSignal>> doneSigs;
    {
        std::lock_guard lock(m_queueMu);
        for (auto it = m_workQueue.begin(); it != m_workQueue.end(); ) {
            if (it->action == GtWorkItem::Action::SyncGusDisplay) {
                if (it->doneSignal) doneSigs.push_back(it->doneSignal);
                const uint32_t cur = m_pendingSyncGusCount.load(std::memory_order_relaxed);
                if (cur > 0u) m_pendingSyncGusCount.store(cur - 1u, std::memory_order_release);
                it = m_workQueue.erase(it);
            } else {
                ++it;
            }
        }
        m_hasQueuedWorkAtomic.store(!m_workQueue.empty(), std::memory_order_release);
    }
    for (const auto& sig : doneSigs) {
        if (sig && sig->hEvt) SetEvent(static_cast<HANDLE>(sig->hEvt));
    }
}

void EngineGtController::EnqueueWork(GtWorkItem item) {
    {
        std::lock_guard lock(m_queueMu);
        if (item.action == GtWorkItem::Action::SyncGusDisplay) {
            m_pendingSyncGusCount.fetch_add(1u, std::memory_order_acq_rel);
        }
        m_workQueue.push_back(std::move(item));
        m_hasQueuedWorkAtomic.store(true, std::memory_order_release);
    }
    // Signal GT-exclusive immediate drain atomically without touching `m_lastStepClockSec` off-GT!
    m_forceImmediateDrain.store(true, std::memory_order_release);
}

void EngineGtController::ClearPendingWorkForSession(uint64_t sessionId) {
    std::vector<std::shared_ptr<RestoreIdleSignal>> dropped;
    {
        std::lock_guard lock(m_queueMu);
        for (auto it = m_workQueue.begin(); it != m_workQueue.end(); ) {
            if (it->sessionId == sessionId &&
                it->action != GtWorkItem::Action::Restore &&
                it->action != GtWorkItem::Action::SyncGusDisplay)
            {
                if (it->doneSignal) dropped.push_back(it->doneSignal);
                it = m_workQueue.erase(it);
            } else {
                ++it;
            }
        }
        m_hasQueuedWorkAtomic.store(!m_workQueue.empty(), std::memory_order_release);
    }
    for (const auto& sig : dropped) {
        if (sig && sig->hEvt) SetEvent(static_cast<HANDLE>(sig->hEvt));
    }
}

bool EngineGtController::HasLiveWorld(void* obj) {
    if (!m_refl || !m_refl->IsValidObject(obj)) return false;
    void* w = m_refl->GetWorldOf(obj);
    return w != nullptr && m_refl->IsValidObject(w);
}

void EngineGtController::ResolveEngineAndController(void*& outGe, void*& outWorldCtx, void*& outActivePc) {
    outGe       = nullptr;
    outWorldCtx = nullptr;
    outActivePc = nullptr;
    if (!m_refl) return;

    void* ge = m_refl->FindGameEngine();
    if (m_refl->IsValidObject(ge)) outGe = ge;

    void* gps = m_refl->FindGameplayStaticsCdo();

    void* activeGi = nullptr;
    auto gis = m_refl->FindAllGameInstances();
    for (void* gi : gis) {
        if (!m_refl->IsValidObject(gi)) continue;
        if (HasLiveWorld(gi)) {
            outWorldCtx = gi;
        }
        // Prefer standard BlueprintPure UGameplayStatics::GetPlayerController(gi, 0), falling back to reflected LocalPlayers[0].
        void* pc = nullptr;
        if (gps && HasLiveWorld(gi)) {
            pc = m_refl->GetPlayerController0(gps, gi);
        }
        if (!m_refl->IsValidObject(pc)) {
            pc = m_refl->GetLocalPlayer0Controller(gi);
        }
        if (m_refl->IsValidObject(pc)) {
            outActivePc = pc;
            activeGi = gi;
            break;
        }
    }

    if (!m_refl->IsValidObject(outActivePc)) {
        outActivePc = nullptr;
        auto pcs = m_refl->FindAllPlayerControllers();
        for (void* pc : pcs) {
            if (!m_refl->IsValidObject(pc)) continue;
            std::wstring fn = m_refl->GetFullName(pc);
            if (fn.find(L":PersistentLevel.") != std::wstring::npos) {
                outActivePc = pc;
                break;
            }
        }
    }

    if (HasLiveWorld(outActivePc)) {
        outWorldCtx = outActivePc;
    } else if (!HasLiveWorld(outWorldCtx)) {
        outWorldCtx = nullptr;
    }

    // A live PersistentLevel PC is also a valid fallback on hosts without a
    // discoverable GameInstance. Do not cache a missing controller.
    m_frameContext = {};
    if (outGe && outActivePc && outWorldCtx == outActivePc) {
        m_frameContext.engine = m_refl->MakeWeak(outGe);
        if (activeGi) m_frameContext.instance = m_refl->MakeWeak(activeGi);
        m_frameContext.worldCtx = m_refl->MakeWeak(outWorldCtx);
        m_frameContext.activePc = m_frameContext.worldCtx;
    }

    // Track active UWorld identity via serial-validated WeakObjectHandle (never dereferencing GC-freed UWorld*!).
    void* liveW = outWorldCtx ? m_refl->GetWorldOf(outWorldCtx) : nullptr;
    WeakObjectHandle liveWh = liveW ? m_refl->MakeWeak(liveW) : WeakObjectHandle{};
    if (!liveWh.IsNull() && liveWh != m_lastObservedWorld) {
        if (!m_lastObservedWorld.IsNull()) {
            ++m_worldGen;
            m_worldGenAtomic.store(m_worldGen, std::memory_order_release);
            if (m_lastStampKind == StampKind::WorldTime) {
                m_worldTravelAnchor = true;
                m_lastStampWorld    = WeakObjectHandle{};
            }
            m_lastStepClockSec = -1000.0;
        }
        m_lastObservedWorld = liveWh;
    }
}

std::string EngineGtController::DetectEngineHdrColorSpace(void* ksl, const LiveCaptureStatusSnapshot& st) {
    if (!m_refl || !m_refl->IsValidObject(ksl)) return "";
    auto hdrEn = m_refl->ReadCvarFloat(ksl, L"r.HDR.EnableHDROutput");
    if (!hdrEn || *hdrEn < 0.5) return "";
    auto outDev = m_refl->ReadCvarFloat(ksl, L"r.HDR.Display.OutputDevice");
    if (outDev) {
        int devInt = static_cast<int>(std::floor(*outDev + 0.5));
        if (devInt == 5 || devInt == 6) return "scrgb";
        if (devInt == 3 || devInt == 4) return "hdr10_pq";
    }
    if (st.swapchainFormat.find("R16G16B16A16") != std::string::npos) {
        return "scrgb";
    }
    return "hdr10_pq";
}

double EngineGtController::ComputeSafePoolSizeMib(
    void*                            ksl,
    const LiveCaptureStatusSnapshot& st,
    const std::string&               setResCmd,
    double                           targetFrac,
    std::optional<double>            explicitDesiredMib,
    bool                             allowGrowExisting)
{
    const double budgetMib = st.vramBudgetMib;
    const double usageMib  = st.vramUsageMib;
    const double totalMib  = st.vramMib;
    const double capMib    = (budgetMib > 0.0) ? budgetMib : totalMib;
    const double frac      = (targetFrac > 0.0) ? targetFrac : 0.45;
    std::optional<double> curPoolMib;
    if (m_refl && m_refl->IsValidObject(ksl)) {
        curPoolMib = m_refl->ReadCvarFloat(ksl, L"r.Streaming.PoolSize");
    }

    const bool hasExplicit = explicitDesiredMib.has_value() && (*explicitDesiredMib > 0.0);
    if (capMib <= 0.0) {
        if (hasExplicit) {
            return std::max(1.0, std::floor(*explicitDesiredMib));
        }
        double fallback = std::max(128.0, std::floor(4096.0 * frac));
        if (!allowGrowExisting && curPoolMib && *curPoolMib > 0.0) {
            fallback = std::min(fallback, std::floor(*curPoolMib));
        }
        return fallback;
    }

    const double pixels     = ParseTargetResPixels(st, setResCmd);
    const double reserveMib = ComputeVramReserveMib(capMib, pixels);
    const double desired    = hasExplicit
        ? std::floor(*explicitDesiredMib)
        : std::max(1.0, std::floor(capMib * frac));
    double upperCap = desired;
    if (!allowGrowExisting && !hasExplicit && curPoolMib && *curPoolMib > 0.0) {
        upperCap = std::min(upperCap, std::floor(*curPoolMib));
    }

    double safeMax = upperCap;
    if (budgetMib > 0.0 && usageMib > 0.0) {
        const double headroomMib = budgetMib - usageMib;
        double availableForPool = 0.0;
        if (curPoolMib && *curPoolMib > 0.0) {
            const double maxResidentPool = std::min(usageMib, *curPoolMib);
            availableForPool = maxResidentPool + headroomMib - reserveMib;
        } else if (headroomMib > reserveMib) {
            availableForPool = (headroomMib - reserveMib) + std::min(usageMib * 0.20, upperCap);
        } else {
            availableForPool = headroomMib - reserveMib;
        }
        safeMax = std::min(safeMax, std::floor(availableForPool));
    } else if (budgetMib > 0.0) {
        safeMax = std::min(safeMax, std::floor(budgetMib - reserveMib));
    }
    return std::max(1.0, std::floor(safeMax));
}

bool EngineGtController::IsLiveVramHeadroomTight(const LiveCaptureStatusSnapshot& st, const std::string& setResCmd) {
    if (st.vramBudgetMib <= 0.0 || st.vramUsageMib <= 0.0) return false;
    const double pixels     = ParseTargetResPixels(st, setResCmd);
    const double reserveMib = ComputeVramReserveMib(st.vramBudgetMib, pixels);
    return (st.vramUsageMib + reserveMib >= st.vramBudgetMib);
}

bool EngineGtController::ShouldEnforceFrameGenOff(const ParsedEngineOptions& opts) {
    return (opts.hasProfile && (!opts.hasDisableFrameGen || opts.disableFrameGen)) ||
           (opts.hasDisableFrameGen && opts.disableFrameGen);
}

bool EngineGtController::ValidateStaticOptions(const ParsedEngineOptions& opts, std::string& outErr) {
    if (opts.deterministicAudio) {
        const std::string srLow = ToLowerAscii(opts.superRealtime);
        if ((opts.hasExplicitSuperRealtimeMult && opts.superRealtimeMult > 1.0 + 1e-9) ||
            srLow == "on" || srLow == "true" || srLow == "force")
        {
            outErr = "deterministic_audio_conflicts_with_super_realtime_dilation";
            return false;
        }
    }
    if (ShouldEnforceFrameGenOff(opts)) {
        for (const auto& [cname, rawVal] : opts.cvars) {
            if (IsFrameGenCvar(cname) && std::fabs(rawVal) > 0.001) {
                outErr = "conflicting_frame_gen_cvar:" + cname;
                return false;
            }
        }
    }
    return true;
}

bool EngineGtController::ValidateOptionsJson(const std::string& json, std::string* outErr) {
    ParsedEngineOptions opts{};
    if (!ParseOptionsJson(json, opts)) {
        if (outErr) *outErr = "invalid_engine_options_json";
        return false;
    }
    std::string err;
    if (!ValidateStaticOptions(opts, err)) {
        if (outErr) *outErr = std::move(err);
        return false;
    }
    return true;
}

bool EngineGtController::ParseOptionsJson(const std::string& json, ParsedEngineOptions& o) {
    o = ParsedEngineOptions{};
    if (json.empty()) return true;
    JsonVal root;
    MiniJsonParser parser(json);
    if (!parser.Parse(root) || root.type != JsonVal::Type::Object) return false;

    double num = 0.0;
    if (const auto* v = root.Get("fixed_fps"); v && v->AsNumber(num))       { o.hasFixedFps = true; o.fixedFps = num; }
    else if (const auto* vf = root.Get("fps"); vf && vf->AsNumber(num))     { o.hasFixedFps = true; o.fixedFps = num; }

    if (const auto* v = root.Get("profile"); v && v->type == JsonVal::Type::String && !v->strVal.empty()) {
        o.hasProfile = true;
        o.profile    = v->strVal;
    }
    if (const auto* v = root.Get("res_cmd"); v && v->type == JsonVal::Type::String)        o.resCmd = v->strVal;
    if (const auto* v = root.Get("set_res_4k"); v && v->type == JsonVal::Type::Bool)       { o.hasSetRes4k = true; o.setRes4k = v->boolVal; }
    if (const auto* v = root.Get("vsync"); v && v->AsNumber(num))                          { o.hasVsync = true; o.vsync = num; }
    if (const auto* v = root.Get("max_fps"); v && v->AsNumber(num))                        { o.hasMaxFps = true; o.maxFps = num; }
    if (const auto* v = root.Get("unfocused_fps_limit"); v && v->AsNumber(num))            { o.hasUnfocusedFpsLimit = true; o.unfocusedFpsLimit = num; }
    if (const auto* v = root.Get("screen_percentage"); v && v->AsNumber(num))              { o.hasScreenPercentage = true; o.screenPercentage = num; }
    if (const auto* v = root.Get("disable_frame_gen"); v && v->type == JsonVal::Type::Bool){ o.hasDisableFrameGen = true; o.disableFrameGen = v->boolVal; }
    if (const auto* v = root.Get("strict_cvars"); v && v->type == JsonVal::Type::Bool)     { o.hasStrictCvars = true; o.strictCvars = v->boolVal; }
    if (const auto* v = root.Get("hide_hud"); v && v->type == JsonVal::Type::Bool)         o.hideHud = v->boolVal;
    if (const auto* v = root.Get("clear_camera_fade"); v) {
        if (v->type == JsonVal::Type::Bool) {
            o.clearCameraFade = v->boolVal ? CameraFadeMode::AssertNotFading : CameraFadeMode::None;
        } else if (v->type == JsonVal::Type::String) {
            std::string mode = ToLowerAscii(v->strVal);
            if (mode == "force_clear") {
                o.clearCameraFade = CameraFadeMode::ForceClear;
            } else if (mode == "assert_not_fading" || mode == "true") {
                o.clearCameraFade = CameraFadeMode::AssertNotFading;
            } else if (mode == "false" || mode == "none" || mode.empty()) {
                o.clearCameraFade = CameraFadeMode::None;
            } else {
                return false;
            }
        } else {
            return false;
        }
    }
    if (const auto* v = root.Get("disable_camera_cuts"); v && v->type == JsonVal::Type::Bool) o.disableCameraCuts = v->boolVal;
    if (const auto* v = root.Get("allow_unverified_delta"); v && v->type == JsonVal::Type::Bool) o.allowUnverifiedDelta = v->boolVal;
    if (const auto* v = root.Get("_det_audio"); v && v->type == JsonVal::Type::Bool) o.deterministicAudio = v->boolVal;
    if (const auto* v = root.Get("_async_res_timeout_ms"); v && v->type == JsonVal::Type::Number && v->numVal > 0.0) {
        o.asyncResTimeoutMs = static_cast<uint32_t>(std::clamp(v->numVal, 500.0, 60000.0));
    }
    if (const auto* v = root.Get("one_frame_thread_lag"); v && v->AsNumber(num)) { o.hasOneFrameThreadLag = true; o.oneFrameThreadLag = num; }
    if (const auto* v = root.Get("super_realtime"); v && v->type == JsonVal::Type::String) o.superRealtime = v->strVal;
    if (const auto* v = root.Get("super_realtime_mult"); v && v->AsNumber(num)) {
        o.superRealtimeMult = num;
        o.hasExplicitSuperRealtimeMult = true;
    }

    if (const auto* cv = root.Get("cvars"); cv && cv->type == JsonVal::Type::Object) {
        for (const auto& [k, val] : cv->objVal) {
            if (val.AsNumber(num)) o.cvars[k] = num;
        }
    }
    if (const auto* ocv = root.Get("optional_cvars"); ocv && ocv->type == JsonVal::Type::Object) {
        for (const auto& [k, val] : ocv->objVal) {
            if (val.AsNumber(num)) o.optionalCvars[k] = num;
        }
    }

    const JsonVal* zh = root.Get("_zc_hints");
    if (!zh || zh->type != JsonVal::Type::Object) zh = &root;
    if (const auto* v = zh->Get("ds"); v && v->AsNumber(num))                   o.zcDownscale = static_cast<int>(num);
    else if (const auto* v2 = zh->Get("downscale_factor"); v2 && v2->AsNumber(num)) o.zcDownscale = static_cast<int>(num);

    if (const auto* v = zh->Get("lv"); v)                                       o.zcLowVram = (v->AsTriInt() == 1);
    else if (const auto* v2 = zh->Get("low_vram"); v2)                          o.zcLowVram = (v2->AsTriInt() == 1);

    if (const auto* v = zh->Get("qm"); v && v->type == JsonVal::Type::String)   o.zcQualityMode = v->strVal;
    else if (const auto* v2 = zh->Get("quality_mode"); v2 && v2->type == JsonVal::Type::String) o.zcQualityMode = v2->strVal;

    if (const auto* v = zh->Get("pr"); v && v->type == JsonVal::Type::String)   o.zcPreset = v->strVal;
    else if (const auto* v2 = zh->Get("preset"); v2 && v2->type == JsonVal::Type::String) o.zcPreset = v2->strVal;

    if (const auto* v = zh->Get("rc"); v && v->type == JsonVal::Type::String)   o.zcRc = v->strVal;
    if (const auto* v = zh->Get("qp"); v && v->AsNumber(num))                   o.zcQp = static_cast<int>(num);
    if (const auto* v = zh->Get("mp"); v && v->type == JsonVal::Type::String)   o.zcMultipass = v->strVal;
    else if (const auto* v2 = zh->Get("multipass"); v2 && v2->type == JsonVal::Type::String) o.zcMultipass = v2->strVal;

    if (const auto* v = zh->Get("saq"); v)                                      o.zcSpatialAq = v->AsTriInt();
    else if (const auto* v2 = zh->Get("spatial_aq"); v2)                        o.zcSpatialAq = v2->AsTriInt();

    if (const auto* v = zh->Get("taq"); v)                                      o.zcTemporalAq = v->AsTriInt();
    else if (const auto* v2 = zh->Get("temporal_aq"); v2)                       o.zcTemporalAq = v2->AsTriInt();

    if (const auto* v = zh->Get("ch"); v && v->type == JsonVal::Type::String)   o.zcChroma = v->strVal;
    else if (const auto* v2 = zh->Get("chroma"); v2 && v2->type == JsonVal::Type::String) o.zcChroma = v2->strVal;

    if (const auto* v = zh->Get("cd"); v && v->type == JsonVal::Type::String)   o.zcCodec = v->strVal;
    else if (const auto* v2 = zh->Get("codec"); v2 && v2->type == JsonVal::Type::String) o.zcCodec = v2->strVal;

    if (const auto* v = zh->Get("a10"); v)                                      o.zcAllow10Bit = (v->AsTriInt() != 0);
    else if (const auto* v2 = root.Get("allow_10bit"); v2)                      o.zcAllow10Bit = (v2->AsTriInt() != 0);

    if (const auto* v = zh->Get("phdr"); v)                                     o.zcPreserveHdr10 = (v->AsTriInt() == 1);
    else if (const auto* v2 = root.Get("preserve_hdr10"); v2)                   o.zcPreserveHdr10 = (v2->AsTriInt() == 1);

    if (const auto* v = zh->Get("scs"); v && v->type == JsonVal::Type::String)  o.zcSourceCs = v->strVal;
    else if (const auto* v2 = zh->Get("source_color_space"); v2 && v2->type == JsonVal::Type::String) o.zcSourceCs = v2->strVal;

    if (const auto* v = zh->Get("ow"); v && v->AsNumber(num))                   o.zcOutW = static_cast<int>(num);
    else if (const auto* v2 = zh->Get("output_width"); v2 && v2->AsNumber(num)) o.zcOutW = static_cast<int>(num);

    if (const auto* v = zh->Get("oh"); v && v->AsNumber(num))                   o.zcOutH = static_cast<int>(num);
    else if (const auto* v2 = zh->Get("output_height"); v2 && v2->AsNumber(num)) o.zcOutH = static_cast<int>(num);

    return true;
}

bool EngineGtController::ApplyDisplayMode(
    void* ksl, void* worldCtx, void* pc, EngineOverrideState& state, bool restoring)
{
    // ProcessEvent succeeding only proves dispatch. Shipping builds may silently
    // discard console commands. Compare the full mode including w / wf / f.
    const std::string cmd = restoring ? state.origResCmd : state.activeSetResCmd;
    std::string target;
    const bool recognized = NormalizeSetResSpec(cmd, target);
    const bool dispatched = m_refl->ExecuteConsoleCommand(ksl, worldCtx, Utf8ToWide(cmd), pc);
    if (m_unloadAbortCurrentGtOp) return false;
    if (!recognized) return dispatched;

    // A dimensions-only readback cannot confirm an explicit change of mode.
    std::string inheritedMode = SetResModeSuffix(state.origResCmd);
    if (SetResModeSuffix(state.activeSetResCmd) != inheritedMode) inheritedMode.clear();
    auto readMode = [&](std::string& mode) {
        std::string raw;
        return m_refl->ReadCvarString(ksl, L"r.SetRes", raw) && NormalizeSetResSpec(raw, mode, inheritedMode);
    };
    std::string live;
    if (dispatched) {
        if (readMode(live)) {
            if (live == target) return true;
        } else if (!restoring) {
            // Give a normal console resize a frame before trying a second route.
            state.resolutionRoute = ResolutionRoute::UnverifiedConsole;
            return true;
        } else if (state.resolutionRoute != ResolutionRoute::GameSettings) {
            return true;
        }
    }
    if (m_unloadAbortCurrentGtOp) return false;
    void* gusCdo = m_refl->FindGameUserSettingsCdo();
    if (!m_refl->IsValidObject(gusCdo) || !m_refl->ApplyResolutionViaGus(gusCdo, target)) return false;
    state.resolutionRoute = ResolutionRoute::GameSettings;
    // Apply still has to pass the actual SwapChain dimensions on a later tick.
    // Restore has no handshake, so keep a mismatched request queued for retry.
    if (m_unloadAbortCurrentGtOp) return false;
    if (!restoring) return true;
    std::string restored;
    return readMode(restored) ? restored == target : live.empty();
}

bool EngineGtController::PrepareDeterministicOnGameThread(
    const ParsedEngineOptions& opts,
    ActiveVerification&        outVerify,
    bool&                      outTransientWorldUnavailable,
    std::string&               outErr)
{
    outTransientWorldUnavailable = false;
    outErr.clear();
    if (!m_refl || !m_sink) {
        outErr = "reflection_or_sink_not_attached";
        return false;
    }

    void* ge = nullptr;
    void* worldCtx = nullptr;
    void* activePc = nullptr;
    ResolveEngineAndController(ge, worldCtx, activePc);
    void* ksl = m_refl->FindKismetSystemLibraryCdo();

    if (m_hasSavedState) {
        RestoreEngineStateSyncOnGameThread();
    } else if (m_hasDeferredRestore) {
        FlushDeferredRestore();
    }

    const LiveCaptureStatusSnapshot st = m_sink->QueryLiveStatus();

    double requestedMult = (opts.superRealtimeMult > 0.0) ? opts.superRealtimeMult : 1.0;
    if (!ValidateStaticOptions(opts, outErr)) {
        return false;
    }
    if (opts.deterministicAudio) {
        // Automatically clamp profile default `super_realtime: "auto"` to 1.0x so deterministic audio stays 1:1!
        requestedMult = 1.0;
    } else if (opts.superRealtime == "auto" && requestedMult <= 1.0 && opts.hasProfile) {
        if (opts.profile == "agent_fast") requestedMult = 3.0;
        else if (opts.profile == "flagship_max") requestedMult = 4.0;
        else requestedMult = 2.0;
    }
    const bool slomoPresent = !m_refl->FindAllMovieSceneSlomoTracks().empty();
    const double activeMult = (!opts.deterministicAudio && requestedMult > 1.0 && !slomoPresent) ? std::min(requestedMult, 6.0) : 1.0;

    std::string setResCmd = opts.resCmd;
    if (setResCmd.empty() && opts.hasProfile && opts.profile == "master_4k_native" &&
        (!opts.hasSetRes4k || opts.setRes4k))
    {
        setResCmd = "r.SetRes 3840x2160w";
    }

    m_hasSavedState       = true;
    m_savedState          = EngineOverrideState{};
    m_savedState.applySeq = m_sink ? m_sink->AllocateCrossModuleApplySeq() : 0;

    const bool hasPendingWinResize = (m_sink != nullptr && m_sink->HasPendingWindowResize(m_appliedSession));
    if (hasPendingWinResize) {
        uint32_t pw = 0, ph = 0;
        if (m_sink->GetPendingWindowResizeSize(m_appliedSession, pw, ph) && pw > 0u && ph > 0u) {
            m_savedState.tempWinW = static_cast<int>(pw);
            m_savedState.tempWinH = static_cast<int>(ph);
        }
    }
    if (!setResCmd.empty() || hasPendingWinResize) {
        if (m_hasDeferredRestore && m_deferredRestore.origGusDisplay.valid) {
            m_savedState.origGusDisplay = m_deferredRestore.origGusDisplay;
        } else if (m_postRestoreGusGuard.snap.valid) {
            // Only inherit the post-restore guard if the user has not switched to a third resolution.
            if (SweepPostRestoreGusGuardOnce() && m_postRestoreGusGuard.snap.valid) {
                m_savedState.origGusDisplay = m_postRestoreGusGuard.snap;
            }
            ClearPostRestoreGusGuard();
        }
        if (!m_savedState.origGusDisplay.valid) {
            void* gusCdoSnap = m_refl->FindGameUserSettingsCdo();
            if (m_refl->IsValidObject(gusCdoSnap)) {
                GusDisplaySnapshot snap{};
                if (m_refl->SnapshotGusDisplaySettings(gusCdoSnap, snap) && snap.valid) {
                    m_savedState.origGusDisplay = snap;
                }
            }
        }
    } else if (m_postRestoreGusGuard.snap.valid) {
        // Flush once and retire before starting an unrelated session (e.g. vsync-only) so a
        // prior session's guard can never linger paused and fire after the new session ends.
        // If the flush fails, preserve the snapshot in `m_deferredRestore` instead of dropping it!
        const bool stillArmed = SweepPostRestoreGusGuardOnce();
        if (stillArmed && !m_postRestoreGusGuard.lastWriteOk &&
            !m_unloadAbortCurrentGtOp && !m_deferredExitRestorePending)
        {
            PromotePostRestoreGusGuardToDeferredOnGt();
        }
        ClearPostRestoreGusGuard();
        SyncAtomicFlags();
    }

    if (!setResCmd.empty()) {
        if (m_hasDeferredRestore && !m_deferredRestore.origResCmd.empty()) {
            m_savedState.origResCmd = m_deferredRestore.origResCmd;
            m_savedState.resolutionRoute = m_deferredRestore.resolutionRoute;
        } else {
            void* gusCdo = m_refl->FindGameUserSettingsCdo();
            if (gusCdo) {
                std::string origRes;
                if (m_refl->ReadOriginalResCmd(gusCdo, origRes)) {
                    m_savedState.origResCmd = origRes;
                }
            }
            std::string liveSetRes;
            std::string liveNorm;
            if (m_refl->IsValidObject(ksl) && m_refl->ReadCvarString(ksl, L"r.SetRes", liveSetRes) &&
                NormalizeSetResSpec(liveSetRes, liveNorm, SetResModeSuffix(m_savedState.origResCmd)))
            {
                m_savedState.origResCmd = liveNorm;
            }
        }
        // Resolve a bare WxH once, before any settings change. Both ApplyDisplayMode
        // and VerifyActiveHandshake must use the same mode, even on a later tick.
        std::string normalized;
        if (NormalizeSetResSpec(setResCmd, normalized, SetResModeSuffix(m_savedState.origResCmd))) {
            setResCmd = std::move(normalized);
        }
        m_savedState.activeSetResCmd = setResCmd;
    }

    const double effFps = opts.hasFixedFps ? opts.fixedFps : 60.0;
    if ((opts.hasFixedFps || opts.hasProfile) && m_refl->IsValidObject(ge)) {
        bool origUseFixed = false;
        double origFixedFps = 60.0;
        if (m_hasDeferredRestore && m_deferredRestore.hadGe) {
            origUseFixed = m_deferredRestore.bUseFixedFrameRate;
            origFixedFps = m_deferredRestore.fixedFrameRate;
            m_deferredRestore.hadGe = false;
        } else {
            m_refl->ReadEngineFixedFrameRate(ge, origUseFixed, origFixedFps);
        }
        m_savedState.hadGe              = true;
        m_savedState.bUseFixedFrameRate = origUseFixed;
        m_savedState.fixedFrameRate     = origFixedFps;
        m_refl->WriteEngineFixedFrameRate(ge, true, effFps * activeMult);
    }

    if (activeMult > 1.0) {
        if (!HasLiveWorld(worldCtx)) {
            outTransientWorldUnavailable = true;
            return false;
        }
        void* gps = m_refl->FindGameplayStaticsCdo();
        if (m_refl->IsValidObject(gps)) {
            void* actualWorld = m_refl->GetWorldOf(worldCtx);
            if (!m_refl->IsValidObject(actualWorld)) {
                outTransientWorldUnavailable = true;
                return false;
            }
            auto curDil = m_refl->GetGlobalTimeDilation(gps, worldCtx);
            if (curDil && *curDil > 0.0) m_savedState.origTimeDilation = *curDil;
            m_savedState.hadTimeDilation   = true;
            m_savedState.timeDilationWorld = m_refl->MakeWeak(actualWorld);
            m_refl->SetGlobalTimeDilation(gps, worldCtx, activeMult);
        }
    }

    struct CvarEntry {
        std::string name;
        double      val              = 0.0;
        bool        isOptional       = false;
        bool        allowClamped     = false;
        bool        allowZeroUnreg   = false;
    };
    std::vector<CvarEntry> cvarPairs;
    auto pushCvar = [&](const std::string& name, double val, bool isOpt, bool allowClamp, bool allowZeroUnreg) {
        cvarPairs.push_back({ name, val, isOpt, allowClamp, allowZeroUnreg });
    };

    const bool callerHasExplicitPool =
        (opts.cvars.find("r.Streaming.PoolSize") != opts.cvars.end()) ||
        (opts.optionalCvars.find("r.Streaming.PoolSize") != opts.optionalCvars.end());
    const bool callerHasExplicitOneFrameLag =
        (opts.cvars.find("r.OneFrameThreadLag") != opts.cvars.end()) ||
        (opts.optionalCvars.find("r.OneFrameThreadLag") != opts.optionalCvars.end());
    const bool callerHasExplicitGtSyncType =
        (opts.cvars.find("r.GTSyncType") != opts.cvars.end()) ||
        (opts.optionalCvars.find("r.GTSyncType") != opts.optionalCvars.end());
    const bool callerHasExplicitIdleWhenNotFg =
        (opts.cvars.find("t.IdleWhenNotForeground") != opts.cvars.end()) ||
        (opts.optionalCvars.find("t.IdleWhenNotForeground") != opts.optionalCvars.end());
    const bool enforceFrameGenOff = ShouldEnforceFrameGenOff(opts);

    bool pushedIdleWhenNotFg = false;
    if (opts.deterministicAudio) {
        if (!callerHasExplicitOneFrameLag) {
            const double lagTarget = opts.hasOneFrameThreadLag ? opts.oneFrameThreadLag : 0.0;
            pushCvar("r.OneFrameThreadLag", lagTarget, true, false, false);
        }
        if (!callerHasExplicitGtSyncType) {
            pushCvar("r.GTSyncType", 1, true, true, true);
        }
        if (!callerHasExplicitIdleWhenNotFg) {
            pushCvar("t.IdleWhenNotForeground", 0, true, true, true);
            pushedIdleWhenNotFg = true;
        }
    }

    if (opts.hasProfile) {
        pushCvar("r.VSync", 0, false, false, false);
        pushCvar("t.MaxFPS", 0, false, false, false);
        pushCvar("t.UnfocusedFrameRateLimit", 0, false, false, false);
        if (!callerHasExplicitIdleWhenNotFg && !pushedIdleWhenNotFg) {
            pushCvar("t.IdleWhenNotForeground", 0, true, true, true);
            pushedIdleWhenNotFg = true;
        }
        pushCvar("r.Streaming.FullyLoadUsedTextures", 0, true, true, true);
        pushCvar("r.Streaming.LimitPoolSizeToVRAM", 1, true, true, true);
        if (enforceFrameGenOff) {
            pushCvar("r.Streamline.DLSSG.Enable", 0, true, false, false);
            pushCvar("r.NGX.DLSSG.Enable", 0, true, false, false);
            pushCvar("r.FidelityFX.FI.Enabled", 0, true, false, false);
            pushCvar("r.XeFG.Enabled", 0, true, false, false);
        }

        if (opts.profile == "agent_fast") {
            pushCvar("r.SkeletalMeshLODBias", 0, false, false, false);
            pushCvar("r.ScreenPercentage", 67, false, false, false);
        } else if (opts.profile == "balanced_hq") {
            pushCvar("r.MaterialQualityLevel", 3, false, false, false);
            pushCvar("r.SkeletalMeshLODBias", 0, false, false, false);
            pushCvar("r.Lumen.Reflections.DownsampleFactor", 2, true, true, true);
            pushCvar("r.ScreenPercentage", 67, false, false, false);
            if (!callerHasExplicitPool && IsLiveVramHeadroomTight(st, setResCmd)) {
                pushCvar("r.Streaming.PoolSize", ComputeSafePoolSizeMib(ksl, st, setResCmd, 0.40, std::nullopt, false), true, true, true);
            }
        } else if (opts.profile == "master_4k_native") {
            pushCvar("r.ScreenPercentage", 100, false, false, false);
            pushCvar("r.MaterialQualityLevel", 3, false, false, false);
            pushCvar("r.SkeletalMeshLODBias", 0, false, false, false);
            pushCvar("r.Lumen.TraceMeshSDFs.Allow", 1, true, true, true);
            pushCvar("r.Lumen.ScreenProbeGather.DownsampleFactor", 16, true, true, true);
            pushCvar("r.Lumen.Reflections.DownsampleFactor", 2, true, true, true);
            pushCvar("r.LumenScene.SurfaceCache.AtlasSize", 2048, true, true, true);
            if (!callerHasExplicitPool && IsLiveVramHeadroomTight(st, setResCmd)) {
                pushCvar("r.Streaming.PoolSize", ComputeSafePoolSizeMib(ksl, st, setResCmd, 0.40, std::nullopt, false), true, true, true);
            }
        } else if (opts.profile == "flagship_max") {
            double safePool = ComputeSafePoolSizeMib(ksl, st, setResCmd, 0.55, std::nullopt, true);
            pushCvar("r.ScreenPercentage", 100, false, false, false);
            pushCvar("r.MaterialQualityLevel", 3, false, false, false);
            pushCvar("r.SkeletalMeshLODBias", 0, false, false, false);
            pushCvar("r.Streaming.PoolSize", safePool, false, true, false);
            pushCvar("r.Lumen.TraceMeshSDFs.Allow", 1, true, true, true);
            pushCvar("r.Lumen.ScreenProbeGather.DownsampleFactor", 16, true, true, true);
        } else if (opts.profile == "low_vram_safe") {
            double safePool = ComputeSafePoolSizeMib(ksl, st, setResCmd, 0.25, std::nullopt, false);
            pushCvar("r.MaterialQualityLevel", 3, false, false, false);
            pushCvar("r.SkeletalMeshLODBias", 0, false, false, false);
            pushCvar("r.Streaming.PoolSize", safePool, false, true, false);
            pushCvar("r.Lumen.Reflections.DownsampleFactor", 2, true, true, true);
            pushCvar("r.ScreenPercentage", 58, false, false, false);
        }
    }

    const bool strictTrue  = opts.hasStrictCvars && opts.strictCvars;
    const bool strictFalse = opts.hasStrictCvars && !opts.strictCvars;

    for (const auto& [cname, rawVal] : opts.optionalCvars) {
        double cval = rawVal;
        const bool fgCvar = IsFrameGenCvar(cname);
        if (fgCvar && enforceFrameGenOff) {
            cval = 0.0;
        } else if (EqualsIgnoreCaseAscii(cname, "r.Streaming.PoolSize")) {
            cval = ComputeSafePoolSizeMib(ksl, st, setResCmd, 0.0, cval, true);
        }
        const bool allowClamp = !strictTrue && !fgCvar && !EqualsIgnoreCaseAscii(cname, "r.OneFrameThreadLag");
        pushCvar(cname, cval, true, allowClamp, allowClamp);
    }

    if (opts.hasVsync)            pushCvar("r.VSync", opts.vsync, false, false, false);
    if (opts.hasMaxFps)           pushCvar("t.MaxFPS", opts.maxFps, false, false, false);
    if (opts.hasUnfocusedFpsLimit)pushCvar("t.UnfocusedFrameRateLimit", opts.unfocusedFpsLimit, false, false, false);
    if (!opts.hasProfile && enforceFrameGenOff) {
        pushCvar("r.Streamline.DLSSG.Enable", 0, true, false, false);
        pushCvar("r.NGX.DLSSG.Enable", 0, true, false, false);
        pushCvar("r.FidelityFX.FI.Enabled", 0, true, false, false);
        pushCvar("r.XeFG.Enabled", 0, true, false, false);
    }
    if (opts.hasScreenPercentage) pushCvar("r.ScreenPercentage", opts.screenPercentage, false, false, false);

    if (enforceFrameGenOff && !ValidateStaticOptions(opts, outErr)) {
        return false;
    }

    for (const auto& [cname, rawVal] : opts.cvars) {
        double cval = rawVal;
        if (EqualsIgnoreCaseAscii(cname, "r.Streaming.PoolSize")) {
            cval = ComputeSafePoolSizeMib(ksl, st, setResCmd, 0.0, cval, true);
        }
        bool tolerateClamp = false;
        if (strictFalse && !IsFrameGenCvar(cname) && !EqualsIgnoreCaseAscii(cname, "r.OneFrameThreadLag")) {
            tolerateClamp = true;
        } else if (!strictTrue && IsClampingTolerantVendorCvar(cname)) {
            tolerateClamp = true;
        }
        pushCvar(cname, cval, tolerateClamp, tolerateClamp, tolerateClamp);
    }

    CvarDoubleMap                        expectedCvars;
    std::map<std::string, bool, AsciiCaseLess> strictLockedCvars;
    void* gusCdo = m_refl->FindGameUserSettingsCdo();
    const bool canUseGus = m_refl->IsValidObject(gusCdo);

    for (const auto& kv : cvarPairs) {
        const bool hadSavedOrig    = (m_savedState.origCvars.find(kv.name) != m_savedState.origCvars.end());
        const bool hadDeferredOrig = m_hasDeferredRestore &&
            (m_deferredRestore.origCvars.find(kv.name) != m_deferredRestore.origCvars.end());
        std::optional<double> prev;
        if (hadSavedOrig) {
            prev = m_savedState.origCvars[kv.name];
        } else if (hadDeferredOrig) {
            prev = m_deferredRestore.origCvars[kv.name];
        } else {
            prev = m_refl->ReadCvarFloat(ksl, Utf8ToWide(kv.name));
        }

        if (kv.isOptional && !prev.has_value() && m_refl->IsValidObject(ksl)) {
            continue;
        }
        if (!prev.has_value()) {
            outErr = "Cannot snapshot " + kv.name;
            return false;
        }
        if (!HasLiveWorld(worldCtx)) {
            outTransientWorldUnavailable = true;
            return false;
        }
        void* pcArg = HasLiveWorld(activePc) ? activePc : nullptr;

        // Prefer `UGameUserSettings` (`ECVF_SetByGameSetting`) for `r.VSync` when initial CVar value agreed with
        // `UGameUserSettings`; `WriteGameUserSettingCvar` isolates `ApplyNonResolutionSettings()` side effects
        // on `t.MaxFPS` and HDR `FullscreenMode`/`r.SetRes`.
        const bool hadSavedGus    = (m_savedState.origGusCvars.find(kv.name) != m_savedState.origGusCvars.end());
        const bool hadDeferredGus = m_hasDeferredRestore &&
            (m_deferredRestore.origGusCvars.find(kv.name) != m_deferredRestore.origGusCvars.end());
        double gusPrev = 0.0;
        bool hasGusBaseline = false;
        if (hadSavedGus) {
            gusPrev        = m_savedState.origGusCvars[kv.name];
            hasGusBaseline = canUseGus;
        } else if (hadDeferredGus) {
            gusPrev        = m_deferredRestore.origGusCvars[kv.name];
            hasGusBaseline = canUseGus;
        } else if (!hadSavedOrig && !hadDeferredOrig && canUseGus &&
                   m_refl->ReadGameUserSettingCvar(gusCdo, kv.name, gusPrev))
        {
            hasGusBaseline = (std::fabs(gusPrev - *prev) <= 0.001);
        }

        bool appliedViaGus = false;
        if (hasGusBaseline && m_refl->IsValidObject(gusCdo)) {
            if (m_refl->WriteGameUserSettingCvar(ksl, worldCtx, pcArg, gusCdo, kv.name, kv.val)) {
                auto postGus = m_refl->ReadCvarFloat(ksl, Utf8ToWide(kv.name));
                if (postGus.has_value() && std::fabs(*postGus - kv.val) <= 0.001) {
                    appliedViaGus = true;
                } else {
                    // CVar was higher-priority locked (e.g. pre-existing `SetByConsole`);
                    // restore `UGameUserSettings` in-memory field before console fallback.
                    m_refl->WriteGameUserSettingCvar(ksl, worldCtx, pcArg, gusCdo, kv.name, gusPrev);
                }
            }
        }

        if (!appliedViaGus) {
            const std::wstring cmdW = Utf8ToWide(kv.name + " " + FormatCvarValue(kv.val));
            const bool dispatched = m_refl->ExecuteConsoleCommand(ksl, worldCtx, cmdW, pcArg);
            // A read-only optional CVar may have a nonzero value. Don't acquire
            // restore ownership on a no-op or discard an earlier baseline.
            if (kv.isOptional && kv.allowClamped && !hadSavedOrig && !hadDeferredOrig && !m_unloadAbortCurrentGtOp) {
                const auto post = m_refl->ReadCvarFloat(ksl, Utf8ToWide(kv.name));
                if (post && *post == *prev) continue;
                if (kv.allowZeroUnreg && std::fabs(*prev) <= 1e-6 && std::fabs(kv.val) > 0.001 &&
                    (!post || std::fabs(*post) <= 0.001)) continue;
            }
            if (!dispatched) {
                outErr = "Cannot apply " + kv.name;
                return false;
            }
        }

        if (!hadSavedOrig) m_savedState.origCvars[kv.name] = *prev;
        if (appliedViaGus) {
            if (!hadSavedGus) m_savedState.origGusCvars[kv.name] = gusPrev;
        } else {
            m_savedState.origGusCvars.erase(kv.name);
        }
        if (m_hasDeferredRestore) {
            m_deferredRestore.origCvars.erase(kv.name);
            m_deferredRestore.origGusCvars.erase(kv.name);
        }
        if (!kv.allowClamped) {
            expectedCvars[kv.name]     = kv.val;
            strictLockedCvars[kv.name] = true;
        } else if (!strictLockedCvars[kv.name]) {
            expectedCvars.erase(kv.name);
        }
    }

    auto restoreGusDisplayIfSaved = [&]() {
        if (m_savedState.origGusDisplay.valid && !m_unloadAbortCurrentGtOp) {
            void* gusCdoNow = m_refl->FindGameUserSettingsCdo();
            if (m_refl->IsValidObject(gusCdoNow)) {
                (void)m_refl->RestoreGusDisplaySettings(gusCdoNow, m_savedState.origGusDisplay);
            }
        }
    };

    if (!setResCmd.empty()) {
        if (m_savedState.origResCmd.empty()) {
            outErr = "Cannot snapshot the original display mode";
            return false;
        }
        if (!HasLiveWorld(worldCtx)) {
            outTransientWorldUnavailable = true;
            return false;
        }
        if (hasPendingWinResize) {
            std::string winErr;
            if (!m_sink->ApplyPendingWindowResizeOnGameThread(m_appliedSession, winErr)) {
                outErr = winErr.empty() ? "window_resize_failed" : winErr;
                return false;
            }
            if (m_unloadAbortCurrentGtOp) return false;
        }
        void* pcArg = HasLiveWorld(activePc) ? activePc : nullptr;
        if (!ApplyDisplayMode(ksl, worldCtx, pcArg, m_savedState, false)) {
            outErr = "Cannot set display mode";
            return false;
        }
        restoreGusDisplayIfSaved();
        if (m_hasDeferredRestore) {
            m_deferredRestore.origResCmd.clear();
            if (m_savedState.origGusDisplay.valid) m_deferredRestore.origGusDisplay = GusDisplaySnapshot{};
        }
    } else if (hasPendingWinResize) {
        std::string winErr;
        if (!m_sink->ApplyPendingWindowResizeOnGameThread(m_appliedSession, winErr)) {
            outErr = winErr.empty() ? "window_resize_failed" : winErr;
            return false;
        }
        if (m_unloadAbortCurrentGtOp) return false;
        restoreGusDisplayIfSaved();
        if (m_hasDeferredRestore && m_savedState.origGusDisplay.valid) {
            m_deferredRestore.origGusDisplay = GusDisplaySnapshot{};
        }
    }

    if (opts.hideHud) {
        void* hud = m_refl->IsValidObject(activePc) ? m_refl->GetPlayerHud(activePc) : nullptr;
        bool wasVisible = false;
        if (!m_refl->IsValidObject(hud) || !m_refl->ReadHudShowFlag(hud, wasVisible)) {
            outErr = "HUD visibility unavailable";
            return false;
        }
        m_savedState.hud           = m_refl->MakeWeak(hud);
        m_savedState.wasHudVisible = wasVisible;
        m_refl->WriteHudShowFlag(hud, false);
    }

    if (opts.clearCameraFade == CameraFadeMode::AssertNotFading) {
        bool camPresent = false, fading = false;
        const bool readable = m_refl->IsValidObject(activePc) &&
                              m_refl->CheckCameraFadeNotActive(activePc, camPresent, fading);
        if (!camPresent) {
            outErr = "Camera manager unavailable";
            return false;
        }
        if (!readable) {
            if (m_refl->HasStopCameraFadeFunction(activePc)) {
                outErr = "Camera fade state unreadable via reflection "
                         "(PlayerCameraManager fade fields lack UPROPERTY metadata in this UE Shipping build; "
                         "StopCameraFade is available -- use clear_camera_fade=\"force_clear\")";
            } else {
                outErr = "Camera fade state unreadable via reflection";
            }
            return false;
        }
        if (fading) {
            outErr = "Active camera fade cannot be restored through the GameThread API";
            return false;
        }
    } else if (opts.clearCameraFade == CameraFadeMode::ForceClear) {
        CameraFadeSnapshot fadeSnap{};
        if (!m_refl->IsValidObject(activePc) || !m_refl->ForceClearCameraFade(activePc, fadeSnap)) {
            if (fadeSnap.hadState) {
                m_savedState.cameraFade = fadeSnap;
            }
            outErr = "Failed to force-clear camera fade via PlayerCameraManager:StopCameraFade";
            return false;
        }
        if (fadeSnap.hadState) {
            m_savedState.cameraFade = fadeSnap;
        }
    }

    if (opts.disableCameraCuts) {
        auto seqActors = m_refl->FindAllLevelSequenceActors();
        for (void* sa : seqActors) {
            void* sp = m_refl->GetSequencePlayer(sa);
            if (!m_refl->IsValidObject(sp)) continue;
            bool prevDis = false;
            if (m_refl->ReadCameraCutsDisabled(sp, prevDis)) {
                m_savedState.origCameraCuts.push_back({ m_refl->MakeWeak(sp), prevDis });
                m_refl->WriteCameraCutsDisabled(sp, true);
            }
        }
    }

    auto appliedPoolNow = m_refl->ReadCvarFloat(ksl, L"r.Streaming.PoolSize");
    auto origPoolIt     = m_savedState.origCvars.find("r.Streaming.PoolSize");
    bool poolShrankSig  = false;
    if (appliedPoolNow && *appliedPoolNow > 0.0 && origPoolIt != m_savedState.origCvars.end()) {
        const double origPool = origPoolIt->second;
        poolShrankSig = (origPool <= 0.0) || (*appliedPoolNow < origPool - 64.0);
    }

    auto lagNow = m_refl->ReadCvarFloat(ksl, L"r.OneFrameThreadLag");
    const bool lagZeroNow = lagNow.has_value() && (std::fabs(*lagNow) <= 0.001);

    outVerify               = ActiveVerification{};
    outVerify.opts          = opts;
    outVerify.ge            = m_refl->MakeWeak(ge);
    outVerify.worldCtx      = m_refl->MakeWeak(worldCtx);
    outVerify.activePc      = m_refl->MakeWeak(activePc);
    outVerify.targetFps     = effFps;
    outVerify.activeMult    = activeMult;
    outVerify.slomoPresent  = slomoPresent;
    outVerify.setResCmd     = setResCmd;
    outVerify.detectedHdrCs = DetectEngineHdrColorSpace(ksl, st);
    outVerify.poolShrankSig = poolShrankSig;
    outVerify.oneFrameLagZeroVerified = lagZeroNow;
    outVerify.expectedCvars = std::move(expectedCvars);
    SyncAtomicFlags();
    return true;
}

bool EngineGtController::VerifyActiveHandshake(int verifyTick, std::string& outReason) {
    outReason.clear();
    if (!m_refl || !m_sink) {
        outReason = "reflection_or_sink_not_attached";
        return false;
    }

    ActiveVerification& av = m_activeVerify;
    void* latestGe = nullptr;
    void* latestWorld = nullptr;
    void* latestPc = nullptr;
    ResolveEngineAndController(latestGe, latestWorld, latestPc);

    void* avGe       = m_refl->ResolveWeak(av.ge);
    void* avWorldCtx = m_refl->ResolveWeak(av.worldCtx);
    void* avActivePc = m_refl->ResolveWeak(av.activePc);
    void* avKsl      = m_refl->FindKismetSystemLibraryCdo();

    if (!m_refl->IsValidObject(avGe) && m_refl->IsValidObject(latestGe))         { avGe = latestGe; av.ge = m_refl->MakeWeak(avGe); }
    if (!HasLiveWorld(avWorldCtx) && HasLiveWorld(latestWorld))                  { avWorldCtx = latestWorld; av.worldCtx = m_refl->MakeWeak(avWorldCtx); }
    if (!HasLiveWorld(avActivePc) && HasLiveWorld(latestPc))                     { avActivePc = latestPc; av.activePc = m_refl->MakeWeak(avActivePc); }

    if (av.opts.hasFixedFps || av.opts.hasProfile) {
        bool useFixed = false;
        double curFps = 0.0;
        if (!m_refl->IsValidObject(avGe) ||
            !m_refl->ReadEngineFixedFrameRate(avGe, useFixed, curFps) ||
            !useFixed ||
            std::fabs(curFps - av.targetFps * av.activeMult) > 0.001)
        {
            outReason = "fixed_framerate_property_mismatch";
            return false;
        }
        if (!av.slomoPresent && !av.opts.allowUnverifiedDelta) {
            void* gps = m_refl->FindGameplayStaticsCdo();
            void* activeW = m_refl->IsValidObject(avWorldCtx) ? avWorldCtx : latestWorld;
            if (!m_refl->IsValidObject(gps) || !m_refl->IsValidObject(activeW) || !m_refl->HasGetWorldDeltaSeconds(gps)) {
                outReason = "world_delta_seconds_unavailable";
                return false;
            }
            bool methodUnavail = false;
            auto dt = m_refl->GetWorldDeltaSeconds(gps, activeW, methodUnavail);
            if (methodUnavail) {
                outReason = "world_delta_seconds_unavailable";
                return false;
            }
            if (!dt || !std::isfinite(*dt) || *dt <= 0.0) {
                outReason = "world_delta_seconds_invalid";
                return false;
            }
            const double expectedDt = 1.0 / av.targetFps;
            const double relErr = std::fabs(*dt - expectedDt) / std::max(expectedDt, 1e-6);
            if (relErr > 0.08) {
                char buf[128]{};
                std::snprintf(buf, sizeof(buf), "world_delta_seconds_mismatch(got=%.6f,expected=%.6f)", *dt, expectedDt);
                outReason = buf;
                return false;
            }
        }
    }

    if (av.activeMult > 1.0) {
        void* gps = m_refl->FindGameplayStaticsCdo();
        void* activeW = m_refl->IsValidObject(avWorldCtx) ? avWorldCtx : latestWorld;
        if (!m_refl->IsValidObject(gps) || !m_refl->IsValidObject(activeW) || !m_refl->HasGetGlobalTimeDilation(gps)) {
            outReason = "global_time_dilation_unavailable";
            return false;
        }
        auto curDil = m_refl->GetGlobalTimeDilation(gps, activeW);
        if (!curDil || std::fabs(*curDil - av.activeMult) > 0.001) {
            outReason = "global_time_dilation_mismatch";
            return false;
        }
    }

    if (m_hasSavedState && !m_savedState.hud.IsNull()) {
        void* liveHud = m_refl->ResolveWeak(m_savedState.hud);
        if (m_refl->IsValidObject(liveHud)) {
            bool showHud = false;
            if (m_refl->ReadHudShowFlag(liveHud, showHud) && showHud) {
                outReason = "hud_still_visible";
                return false;
            }
        }
    }

    if (m_hasSavedState) {
        for (const auto& cut : m_savedState.origCameraCuts) {
            void* liveSp = m_refl->ResolveWeak(cut.player);
            if (m_refl->IsValidObject(liveSp)) {
                bool dis = false;
                if (!m_refl->ReadCameraCutsDisabled(liveSp, dis) || !dis) {
                    outReason = "camera_cuts_not_disabled";
                    return false;
                }
            }
        }
    }

    const std::vector<std::pair<std::string, double>> expectedSnap(av.expectedCvars.begin(), av.expectedCvars.end());
    for (const auto& [name, requested] : expectedSnap) {
        if (m_unloadAbortCurrentGtOp) {
            outReason = "mod_unloading";
            return false;
        }
        auto actual = m_refl->ReadCvarFloat(avKsl, Utf8ToWide(name));
        if (m_unloadAbortCurrentGtOp) {
            outReason = "mod_unloading";
            return false;
        }
        if (!actual || std::fabs(*actual - requested) > 0.001) {
            bool retriedViaGus = false;
            void* retryW = HasLiveWorld(avWorldCtx) ? avWorldCtx : latestWorld;
            void* pcArg  = HasLiveWorld(avActivePc) ? avActivePc : nullptr;
            if (HasLiveWorld(retryW) && m_hasSavedState && m_savedState.origGusCvars.find(name) != m_savedState.origGusCvars.end()) {
                void* gusCdo = m_refl->FindGameUserSettingsCdo();
                if (m_refl->IsValidObject(gusCdo) &&
                    m_refl->WriteGameUserSettingCvar(avKsl, retryW, pcArg, gusCdo, name, requested))
                {
                    auto postRetry = m_refl->ReadCvarFloat(avKsl, Utf8ToWide(name));
                    if (postRetry.has_value() && std::fabs(*postRetry - requested) <= 0.001) {
                        retriedViaGus = true;
                    }
                }
            }
            if (!retriedViaGus) {
                if (HasLiveWorld(retryW)) {
                    if (m_refl->ExecuteConsoleCommand(avKsl, retryW, Utf8ToWide(name + " " + FormatCvarValue(requested)), pcArg)) {
                        if (m_hasSavedState) m_savedState.origGusCvars.erase(name);
                    }
                }
            }
            outReason = "cvar_mismatch:" + name;
            return false;
        }
    }

    const LiveCaptureStatusSnapshot st = m_sink->QueryLiveStatus();
    if (!av.setResCmd.empty()) {
        int reqW = 0, reqH = 0;
        if (ParseWxH(av.setResCmd, reqW, reqH)) {
            if (static_cast<int>(st.swapchainWidth) != reqW || static_cast<int>(st.swapchainHeight) != reqH) {
                if (m_hasSavedState && m_savedState.resolutionRoute == ResolutionRoute::UnverifiedConsole) {
                    // No readable r.SetRes. Try GUS once, then require a fresh
                    // observed SwapChain on a subsequent verification tick.
                    m_savedState.resolutionRoute = ResolutionRoute::Console;
                    std::string normalized;
                    void* gusCdo = m_refl->FindGameUserSettingsCdo();
                    if (m_refl->IsValidObject(gusCdo) && NormalizeSetResSpec(av.setResCmd, normalized)) {
                        GusDisplaySnapshot curGus{};
                        int ow = 0, oh = 0;
                        if (!m_savedState.origResCmd.empty()) ParseWxH(m_savedState.origResCmd, ow, oh);
                        if (m_savedState.origGusDisplay.valid &&
                            m_refl->SnapshotGusDisplaySettings(gusCdo, curGus) &&
                            IsLiveGusUserThirdResolution(curGus, m_savedState.origGusDisplay, reqW, reqH, ow, oh))
                        {
                            RecordUserDisplayTakeover(m_appliedSession, curGus);
                            m_savedState.origGusDisplay = GusDisplaySnapshot{};
                            m_savedState.origResCmd.clear();
                            outReason = "user_third_resolution_takeover";
                            return false;
                        }
                        if (m_savedState.origGusDisplay.valid) {
                            (void)m_refl->RestoreGusDisplaySettings(gusCdo, m_savedState.origGusDisplay);
                        }
                        if (m_refl->ApplyResolutionViaGus(gusCdo, normalized))
                            m_savedState.resolutionRoute = ResolutionRoute::GameSettings;
                    }
                }
                outReason = "swapchain_res_pending";
                return false;
            }
        }
    }

    // `UC-5`: Up to 4 extra GameThread ticks (`verifyTick < 5`) for UE texture streaming eviction after shrinking PoolSize;
    // Verify Tick 5 proceeds cleanly so external VRAM load never causes `engine_ack_timeout`.
    if (av.poolShrankSig && verifyTick >= 1 && verifyTick < 5 && st.vramBudgetMib > 0.0 && st.vramUsageMib > 0.0) {
        int srcW = 0, srcH = 0;
        if (!av.setResCmd.empty()) ParseWxH(av.setResCmd, srcW, srcH);
        if (srcW <= 0 || srcH <= 0) {
            srcW = (st.swapchainWidth > 0) ? static_cast<int>(st.swapchainWidth) : 1920;
            srcH = (st.swapchainHeight > 0) ? static_cast<int>(st.swapchainHeight) : 1080;
        }
        int outW = srcW - (srcW % 2);
        int outH = srcH - (srcH % 2);
        if (av.opts.zcDownscale == 2 || (av.opts.hasProfile && av.opts.profile == "agent_fast")) {
            outW = (outW / 2) & ~1;
            outH = (outH / 2) & ~1;
        }
        if (av.opts.zcOutW >= 64 && av.opts.zcOutH >= 64) {
            outW = av.opts.zcOutW - (av.opts.zcOutW % 2);
            outH = av.opts.zcOutH - (av.opts.zcOutH % 2);
        }

        const bool isFp16 = (st.swapchainFormat.find("R16G16B16A16") != std::string::npos);
        const bool isR10  = (st.swapchainFormat.find("R10G10B10A2") != std::string::npos);
        const double srcBpp = isFp16 ? 8.0 : 4.0;
        const bool bgraUavFalse = (st.swapchainFormat.find("B8G8R8A8") != std::string::npos) && !st.uavBgra8;

        std::string codecHint = ToLowerAscii(av.opts.zcCodec.empty() ? "hevc" : av.opts.zcCodec);
        std::string scsOvr    = ToLowerAscii(av.opts.zcSourceCs);
        if (scsOvr == "auto") scsOvr.clear();

        const bool allowEngineHdrFallback = !st.swapchainColorSpaceExplicit && (st.swapchainColorSpace == 0);
        const bool isHdr10Src = (scsOvr == "hdr10" || scsOvr == "hdr10_pq" || scsOvr == "pq") ||
            (scsOvr.empty() && (st.swapchainColorSpace == 12 || (allowEngineHdrFallback && av.detectedHdrCs == "hdr10_pq")));
        const bool isScrgbSrc = (scsOvr == "scrgb" || scsOvr == "linear") ||
            (scsOvr.empty() && (st.swapchainColorSpace == 1 || (allowEngineHdrFallback && av.detectedHdrCs == "scrgb")));

        const bool effAllow10      = av.opts.zcAllow10Bit && (codecHint != "h264") && st.hw10Bit;
        const bool output10Bit     = effAllow10 && (isFp16 || isR10 || isHdr10Src || isScrgbSrc);
        const bool needsHdrTonemap = isScrgbSrc || (isHdr10Src && !(av.opts.zcPreserveHdr10 && output10Bit));
        const bool needsCs         = isFp16 || bgraUavFalse || needsHdrTonemap || (isR10 && !output10Bit) || (outW != srcW) || (outH != srcH);

        constexpr double kMib = 1024.0 * 1024.0;
        const double outPx      = static_cast<double>(outW) * static_cast<double>(outH);
        const double slotMib    = (outPx * 4.0) / kMib;
        const double scratchMib = needsCs ? ((static_cast<double>(srcW) * static_cast<double>(srcH) * srcBpp) / kMib) : 0.0;
        const double uavMib     = needsCs ? slotMib : 0.0;

        const bool lowVramHint = av.opts.zcLowVram || (av.opts.hasProfile && av.opts.profile == "low_vram_safe");
        const std::string& qMode = av.opts.zcQualityMode;
        const std::string& pOv   = av.opts.zcPreset;
        const std::string  rcOv  = ToLowerAscii(av.opts.zcRc);
        const bool compactPreset = lowVramHint || (qMode == "turbo_ull") || (pOv == "p1") || (pOv == "p2") || (pOv == "p3");
        const bool effVbr        = (rcOv == "vbr") || (rcOv.empty() && !lowVramHint && (qMode != "turbo_ull") && !(av.opts.zcQp == 0 && codecHint != "av1"));
        const bool effSpatialAq  = (av.opts.zcSpatialAq == 1) || (av.opts.zcSpatialAq != 0 && effVbr);

        double nvencBpp      = 3.0;
        double nvencFixedMib = 24.0;
        if (!compactPreset || av.opts.zcMultipass == "qres" || effSpatialAq) {
            nvencBpp      += 3.0;
            nvencFixedMib += 16.0;
        }
        if (av.opts.zcMultipass == "fullres") {
            nvencBpp      += 4.0;
            nvencFixedMib += 16.0;
        }
        if (av.opts.zcTemporalAq == 1) {
            nvencBpp      += 3.0;
            nvencFixedMib += 12.0;
        }
        if (av.opts.zcChroma == "444" || av.opts.zcChroma == "422") {
            nvencBpp      += 4.0;
            nvencFixedMib += 12.0;
        }
        const double nvencEstMib = (outPx * nvencBpp) / kMib + nvencFixedMib;
        const double uhqExtraMib = (qMode == "master_uhq") ? ((outPx * 24.0) / kMib + 96.0) : 0.0;
        const double reserveMib  = (qMode == "master_uhq")
            ? std::min(384.0, std::max(64.0, st.vramBudgetMib / 16.0))
            : std::min(64.0, std::max(16.0, st.vramBudgetMib / 64.0));
        const double ringCnt = (qMode == "master_uhq") ? 5.0 : 3.0;
        const double minZcHeadroomMib = ringCnt * slotMib + scratchMib + uavMib + nvencEstMib + uhqExtraMib + reserveMib + 4.0;
        if ((st.vramBudgetMib - st.vramUsageMib) < minZcHeadroomMib) {
            outReason = "waiting_vram_eviction";
            return false;
        }
    }

    return true;
}

bool EngineGtController::FlushDeferredRestore() {
    if (!m_hasDeferredRestore || !m_refl) return true;

    void* ge = nullptr;
    void* worldCtx = nullptr;
    void* activePc = nullptr;
    ResolveEngineAndController(ge, worldCtx, activePc);
    void* ksl = m_refl->FindKismetSystemLibraryCdo();

    EngineOverrideState& st = m_deferredRestore;

    if (st.hadGe) {
        if (m_hasSavedState && m_savedState.hadGe) {
            st.hadGe = false; // Session B inherited baseline and owns GE now (`Case 7`).
        } else if (m_refl->IsValidObject(ge)) {
            if (m_refl->WriteEngineFixedFrameRate(ge, st.bUseFixedFrameRate, st.fixedFrameRate)) {
                st.hadGe = false;
            }
        }
    }

    if (st.hadTimeDilation) {
        if (m_hasSavedState && m_savedState.hadTimeDilation) {
            st.hadTimeDilation   = false;
            st.timeDilationWorld = WeakObjectHandle{};
        } else {
            // Strictly resolve original UWorld weak handle: if GC destroyed the old UWorld or map travel switched
            // to a different live UWorld, NEVER pollute the new world with the old world's saved time dilation!
            void* origWorld = m_refl->ResolveWeak(st.timeDilationWorld);
            void* liveWorld = worldCtx ? m_refl->GetWorldOf(worldCtx) : nullptr;
            if (!m_refl->IsValidObject(origWorld)) {
                st.hadTimeDilation   = false;
                st.timeDilationWorld = WeakObjectHandle{};
            } else if (liveWorld != nullptr && liveWorld != origWorld) {
                st.hadTimeDilation   = false;
                st.timeDilationWorld = WeakObjectHandle{};
            } else {
                void* gps = m_refl->FindGameplayStaticsCdo();
                if (m_refl->IsValidObject(gps) && m_refl->SetGlobalTimeDilation(gps, origWorld, st.origTimeDilation)) {
                    st.hadTimeDilation   = false;
                    st.timeDilationWorld = WeakObjectHandle{};
                }
            }
        }
    }

    // Restore display mode BEFORE CVars (exact reverse order of `PrepareDeterministicOnGameThread`)!
    auto resolveDisplayFilter = [&](const std::string& activeCmd, const std::string& origCmd,
                                    int& tw, int& th, int& ow, int& oh) {
        tw = th = ow = oh = 0;
        if (!activeCmd.empty()) ParseWxH(activeCmd, tw, th);
        if (tw <= 0 || th <= 0) {
            if (st.tempWinW > 0 && st.tempWinH > 0) {
                tw = st.tempWinW;
                th = st.tempWinH;
            }
        }
        if (!origCmd.empty()) ParseWxH(origCmd, ow, oh);
        if ((ow <= 0 || oh <= 0) && st.origWinW > 0 && st.origWinH > 0) {
            ow = st.origWinW;
            oh = st.origWinH;
        }
    };
    auto checkUserThirdResBeforeRestore = [&](const std::string& activeCmd, const std::string& origCmd, GusDisplaySnapshot* outCur = nullptr) -> bool {
        if (!st.origGusDisplay.valid || !m_refl || m_unloadAbortCurrentGtOp) return false;
        void* gusCdoNow = m_refl->FindGameUserSettingsCdo();
        if (!m_refl->IsValidObject(gusCdoNow)) return false;
        GusDisplaySnapshot cur{};
        if (!m_refl->SnapshotGusDisplaySettings(gusCdoNow, cur) || !cur.valid) return false;
        int tw = 0, th = 0, ow = 0, oh = 0;
        resolveDisplayFilter(activeCmd, origCmd, tw, th, ow, oh);
        if (IsLiveGusUserThirdResolution(cur, st.origGusDisplay, tw, th, ow, oh)) {
            if (outCur) *outCur = cur;
            return true;
        }
        return false;
    };
    auto restoreAndArmGusDisplay = [&](int guardTicks, uint64_t guardMs, const std::string& activeCmd, const std::string& origCmd) -> bool {
        if (!st.origGusDisplay.valid) return true;
        GusDisplaySnapshot thirdCur{};
        if (checkUserThirdResBeforeRestore(activeCmd, origCmd, &thirdCur)) {
            RecordUserDisplayTakeover(m_activeRestoreSessionId ? m_activeRestoreSessionId : m_appliedSession, thirdCur);
            st.origGusDisplay = GusDisplaySnapshot{};
            ClearPostRestoreGusGuard();
            return true;
        }
        const GusDisplaySnapshot savedSnap = st.origGusDisplay;
        bool gusRestoredOk = false;
        void* gusCdoRes = m_refl->FindGameUserSettingsCdo();
        if (m_refl->IsValidObject(gusCdoRes)) {
            gusRestoredOk = m_refl->RestoreGusDisplaySettings(gusCdoRes, savedSnap);
            if (gusRestoredOk) {
                GusDisplaySnapshot rb{};
                // RestoreGusDisplaySettings uses viewportResizedOnly=true (leaves FullscreenMode untouched).
                if (!m_refl->SnapshotGusDisplaySettings(gusCdoRes, rb) || !rb.valid ||
                    rb.resX != savedSnap.resX || rb.resY != savedSnap.resY)
                {
                    gusRestoredOk = false;
                }
            }
        }
        if (gusRestoredOk) {
            st.origGusDisplay = GusDisplaySnapshot{};
        }
        if (gusRestoredOk && !m_unloadAbortCurrentGtOp && !m_deferredExitRestorePending && !m_hasSavedState) {
            m_postRestoreGusGuard                = PostRestoreGusGuard{};
            m_postRestoreGusGuard.snap           = savedSnap;
            int tw = 0, th = 0, ow = 0, oh = 0;
            resolveDisplayFilter(activeCmd, origCmd, tw, th, ow, oh);
            m_postRestoreGusGuard.tempW          = tw;
            m_postRestoreGusGuard.tempH          = th;
            m_postRestoreGusGuard.origW          = ow;
            m_postRestoreGusGuard.origH          = oh;
            m_postRestoreGusGuard.remainingTicks = guardTicks;
            m_postRestoreGusGuard.deadlineMs     = GetTickCount64() + guardMs;
            m_postRestoreGusGuard.lastWriteOk    = true;
            m_hasPostRestoreGusGuardAtomic.store(true, std::memory_order_release);
        }
        return gusRestoredOk;
    };
    if (!st.origResCmd.empty()) {
        GusDisplaySnapshot thirdCurRes{};
        if (m_hasSavedState && !m_savedState.activeSetResCmd.empty() && !m_savedState.origResCmd.empty()) {
            st.origResCmd.clear();
            if (m_savedState.origGusDisplay.valid) st.origGusDisplay = GusDisplaySnapshot{};
        } else if (checkUserThirdResBeforeRestore(st.activeSetResCmd, st.origResCmd, &thirdCurRes)) {
            // User deliberately switched to a third resolution before restore (during Recording/Draining):
            // preserve both live resolution and GUS settings without arming post-restore overwrite guard.
            RecordUserDisplayTakeover(m_activeRestoreSessionId ? m_activeRestoreSessionId : m_appliedSession, thirdCurRes);
            st.origResCmd.clear();
            st.origGusDisplay = GusDisplaySnapshot{};
            ClearPostRestoreGusGuard();
        } else if (HasLiveWorld(worldCtx) && m_refl->IsValidObject(ksl)) {
            void* pcArg = HasLiveWorld(activePc) ? activePc : nullptr;
            if (ApplyDisplayMode(ksl, worldCtx, pcArg, st, true)) {
                const std::string restoredActive = st.activeSetResCmd;
                const std::string restoredOrig   = st.origResCmd;
                // F-P2-09: Preserve original live and temporary dimensions BEFORE clearing origResCmd so
                // if the subsequent GUS display restore fails, retries do NOT misclassify the restored
                // live resolution as a user third-resolution edit when menu != live resolution!
                int origLiveW = 0, origLiveH = 0;
                if (ParseWxH(restoredOrig, origLiveW, origLiveH) && origLiveW > 0 && origLiveH > 0) {
                    st.origWinW = origLiveW;
                    st.origWinH = origLiveH;
                }
                int actTmpW = 0, actTmpH = 0;
                if (ParseWxH(restoredActive, actTmpW, actTmpH) && actTmpW > 0 && actTmpH > 0) {
                    st.tempWinW = actTmpW;
                    st.tempWinH = actTmpH;
                }
                st.origResCmd.clear();
                (void)restoreAndArmGusDisplay(8, 5000u, restoredActive, restoredOrig);
            }
        }
    } else if (st.origGusDisplay.valid) {
        GusDisplaySnapshot thirdCurRes{};
        if (m_hasSavedState && m_savedState.origGusDisplay.valid) {
            st.origGusDisplay = GusDisplaySnapshot{};
        } else if (checkUserThirdResBeforeRestore(st.activeSetResCmd, st.origResCmd, &thirdCurRes)) {
            RecordUserDisplayTakeover(m_activeRestoreSessionId ? m_activeRestoreSessionId : m_appliedSession, thirdCurRes);
            st.origGusDisplay = GusDisplaySnapshot{};
            ClearPostRestoreGusGuard();
        } else {
            (void)restoreAndArmGusDisplay(6, 4000u, st.activeSetResCmd, "");
        }
    }
    if (m_unloadAbortCurrentGtOp) {
        SyncAtomicFlags();
        return false;
    }

    if (!st.origCvars.empty()) {
        // Snapshot keys/values before invoking reflection so a re-entrant unload can never invalidate iterators!
        const std::vector<std::pair<std::string, double>> cvarSnap(st.origCvars.begin(), st.origCvars.end());
        void* gusCdo = m_refl->FindGameUserSettingsCdo();
        std::vector<std::string> cleared;
        for (const auto& [cname, origVal] : cvarSnap) {
            if (m_unloadAbortCurrentGtOp) break;
            if (m_hasSavedState && m_savedState.origCvars.find(cname) != m_savedState.origCvars.end()) {
                cleared.push_back(cname);
            } else if (HasLiveWorld(worldCtx) && m_refl->IsValidObject(ksl)) {
                void* pcArg = HasLiveWorld(activePc) ? activePc : nullptr;
                bool restoredViaGus = false;
                auto itGus = st.origGusCvars.find(cname);
                if (itGus != st.origGusCvars.end() && m_refl->IsValidObject(gusCdo)) {
                    if (m_refl->WriteGameUserSettingCvar(ksl, worldCtx, pcArg, gusCdo, cname, itGus->second)) {
                        auto rb = m_refl->ReadCvarFloat(ksl, Utf8ToWide(cname));
                        if (rb.has_value() && std::fabs(*rb - origVal) <= 0.001) {
                            cleared.push_back(cname);
                            restoredViaGus = true;
                        }
                        if (m_unloadAbortCurrentGtOp) break;
                    }
                }
                if (!restoredViaGus && !m_unloadAbortCurrentGtOp) {
                    if (m_refl->ExecuteConsoleCommand(ksl, worldCtx, Utf8ToWide(cname + " " + FormatCvarValue(origVal)), pcArg)) {
                        if (m_unloadAbortCurrentGtOp) {
                            auto rb = m_refl->ReadCvarFloat(ksl, Utf8ToWide(cname));
                            if (rb.has_value() && std::fabs(*rb - origVal) <= 0.001) {
                                cleared.push_back(cname);
                            }
                            break;
                        }
                        auto rb = m_refl->ReadCvarFloat(ksl, Utf8ToWide(cname));
                        if (rb.has_value() && std::fabs(*rb - origVal) <= 0.001) {
                            cleared.push_back(cname);
                        }
                    }
                }
            }
            if (m_unloadAbortCurrentGtOp) break;
        }
        for (const auto& cname : cleared) {
            st.origCvars.erase(cname);
            st.origGusCvars.erase(cname);
        }
    }
    if (m_unloadAbortCurrentGtOp) {
        SyncAtomicFlags();
        return false;
    }

    if (!st.origCameraCuts.empty()) {
        const std::vector<SavedCameraCut> cutSnap = st.origCameraCuts;
        std::vector<SavedCameraCut> remaining;
        size_t idx = 0;
        for (; idx < cutSnap.size(); ++idx) {
            if (m_unloadAbortCurrentGtOp) break;
            const auto& entry = cutSnap[idx];
            if (m_sink && st.applySeq > 0 &&
                m_sink->TryHandoffCameraCutToNewerLayer(entry.player, st.applySeq, entry.wasDisabled))
            {
                continue;
            }
            void* liveSp = m_refl->ResolveWeak(entry.player);
            if (m_refl->IsValidObject(liveSp)) {
                if (!m_refl->WriteCameraCutsDisabled(liveSp, entry.wasDisabled)) {
                    remaining.push_back(entry);
                }
            }
        }
        for (; idx < cutSnap.size(); ++idx) {
            remaining.push_back(cutSnap[idx]);
        }
        st.origCameraCuts = std::move(remaining);
    }
    if (m_unloadAbortCurrentGtOp) {
        SyncAtomicFlags();
        return false;
    }

    if (!st.hud.IsNull()) {
        void* liveHud = m_refl->ResolveWeak(st.hud);
        if (!m_refl->IsValidObject(liveHud)) {
            st.hud = WeakObjectHandle{};
        } else if (m_refl->WriteHudShowFlag(liveHud, st.wasHudVisible)) {
            st.hud = WeakObjectHandle{};
        }
    }

    if (st.cameraFade.hadState) {
        void* liveCam = m_refl->ResolveWeak(st.cameraFade.cameraManager);
        if (!m_refl->IsValidObject(liveCam)) {
            st.cameraFade = CameraFadeSnapshot{};
        } else if (m_refl->RestoreCameraFade(st.cameraFade)) {
            st.cameraFade = CameraFadeSnapshot{};
        }
    }

    if (st.HasPending()) {
        m_hasDeferredRestore = true;
        SyncAtomicFlags();
        return false;
    }
    m_hasDeferredRestore = false;
    st = EngineOverrideState{};
    SyncAtomicFlags();
    return true;
}

uint64_t EngineGtController::GetCameraCutApplySeqForPlayerOnGt(
    const WeakObjectHandle& seqPlayer, uint64_t afterSeq) const
{
    uint64_t bestSeq = 0;
    auto consider = [&](const EngineOverrideState& st) {
        if (st.applySeq <= afterSeq) return;
        for (const auto& entry : st.origCameraCuts) {
            if (entry.player == seqPlayer) {
                if (bestSeq == 0 || st.applySeq < bestSeq) {
                    bestSeq = st.applySeq;
                }
                break;
            }
        }
    };
    if (m_hasSavedState) consider(m_savedState);
    if (m_hasDeferredRestore) consider(m_deferredRestore);
    return bestSeq;
}

bool EngineGtController::HandoffCameraCutsFromOlderLayerOnGt(
    const WeakObjectHandle& seqPlayer, uint64_t camApplySeq, bool origWasDisabled)
{
    EngineOverrideState* bestState = nullptr;
    auto consider = [&](EngineOverrideState& st) {
        if (st.applySeq <= camApplySeq) return;
        for (const auto& entry : st.origCameraCuts) {
            if (entry.player == seqPlayer) {
                if (!bestState || st.applySeq < bestState->applySeq) {
                    bestState = &st;
                }
                break;
            }
        }
    };
    if (m_hasSavedState) consider(m_savedState);
    if (m_hasDeferredRestore) consider(m_deferredRestore);
    if (!bestState) return false;
    bool updated = false;
    for (auto& entry : bestState->origCameraCuts) {
        if (entry.player == seqPlayer) {
            entry.wasDisabled = origWasDisabled;
            updated           = true;
        }
    }
    return updated;
}

bool EngineGtController::RestoreEngineStateSyncOnGameThread() {
    ScopedGtOpDepth opGuard(*this);
    if (!m_hasSavedState && !m_hasDeferredRestore) {
        if (m_postRestoreGusGuard.snap.valid) {
            const bool stillArmed = SweepPostRestoreGusGuardOnce();
            if (stillArmed && !m_postRestoreGusGuard.lastWriteOk &&
                !m_unloadAbortCurrentGtOp && !m_deferredExitRestorePending)
            {
                PromotePostRestoreGusGuardToDeferredOnGt();
                ClearPostRestoreGusGuard();
                DrainPendingSyncGusOnGt();
                SyncAtomicFlags();
                return false;
            }
        }
        DrainPendingSyncGusOnGt();
        SyncAtomicFlags();
        return true;
    }
    MergeSavedIntoDeferredLockedOnGt();
    const bool done = FlushDeferredRestore();
    if (done) {
        DrainPendingSyncGusOnGt();
    }
    SyncAtomicFlags();
    return done;
}

std::optional<int64_t> EngineGtController::ReadEngineFrameCount() {
    void* ksl = m_refl->FindKismetSystemLibraryCdo();
    if (!m_refl->IsValidObject(ksl)) return std::nullopt;
    return m_refl->GetEngineFrameCount(ksl);
}

bool EngineGtController::QueryWorldFrameStamp(double& outStamp, StampKind& outKind, WeakObjectHandle& outWorldHandle,
                                              bool useCache, const std::optional<int64_t>* sampledFrame, double nowClockSec) {
    outStamp       = 0.0;
    outKind        = StampKind::None;
    outWorldHandle = WeakObjectHandle{};
    if (!m_refl) return false;

    void* ge = nullptr;
    void* worldCtx = nullptr;
    void* activePc = nullptr;
    if (useCache && !m_frameContext.activePc.IsNull()) {
        ge = m_refl->ResolveWeak(m_frameContext.engine);
        const bool hasInstance = !m_frameContext.instance.IsNull();
        void* gi = hasInstance ? m_refl->ResolveWeak(m_frameContext.instance) : nullptr;
        activePc = m_refl->ResolveWeak(m_frameContext.activePc);
        void* ctx = m_refl->ResolveWeak(m_frameContext.worldCtx);
        if (m_refl->IsValidObject(ge) && ctx == activePc && HasLiveWorld(ctx) &&
            (!hasInstance || (m_refl->IsValidObject(gi) && m_refl->GetLocalPlayer0Controller(gi) == activePc))) {
            void* w = m_refl->GetWorldOf(ctx);
            if (w && (!hasInstance || w == m_refl->GetWorldOf(gi)) && w == m_refl->ResolveWeak(m_lastObservedWorld)) {
                worldCtx = ctx;
            }
        }
    }
    if (useCache && !worldCtx && nowClockSec < m_frameContext.retryAfter &&
        !m_frameContext.stampOnlyCtx.IsNull()) {
        void* ctx = m_refl->ResolveWeak(m_frameContext.stampOnlyCtx);
        if (HasLiveWorld(ctx) && m_refl->GetWorldOf(ctx) == m_refl->ResolveWeak(m_lastObservedWorld))
            worldCtx = ctx;
    }
    if (!worldCtx) {
        ResolveEngineAndController(ge, worldCtx, activePc);
        if (!HasLiveWorld(worldCtx)) {
            m_frameContext.retryAfter = nowClockSec + 0.05;
            m_frameContext.missingFrame = sampledFrame ? *sampledFrame : ReadEngineFrameCount();
            return false;
        }
        if (!activePc) {
            m_frameContext.stampOnlyCtx = m_refl->MakeWeak(worldCtx);
            m_frameContext.retryAfter = nowClockSec + 0.05;
        }
    }

    const auto fc = sampledFrame ? *sampledFrame : ReadEngineFrameCount();
    if (fc) {
        outStamp = static_cast<double>(*fc);
        outKind = StampKind::EngineFrame;
        return true;
    }

    void* curW = m_refl->GetWorldOf(worldCtx);
    void* gps  = m_refl->FindGameplayStaticsCdo();
    if (m_refl->IsValidObject(gps)) {
        auto wt = m_refl->GetWorldTimeSeconds(gps, worldCtx);
        if (wt.has_value()) {
            outStamp       = *wt;
            outKind        = StampKind::WorldTime;
            outWorldHandle = curW ? m_refl->MakeWeak(curW) : WeakObjectHandle{};
            return true;
        }
    }
    return false;
}

bool EngineGtController::EvaluateFrameStampAdvance(
    double           stamp,
    StampKind        kind,
    WeakObjectHandle worldHandle,
    bool             authoritativeFrameTick)
{
    if (kind == StampKind::None) return false;

    if (kind == StampKind::EngineFrame) {
        if (m_lastStampKind != StampKind::EngineFrame) {
            const bool hadPrior = m_hasLastStamp;
            m_lastStampKind     = StampKind::EngineFrame;
            m_hasLastStamp      = true;
            m_lastStamp         = stamp;
            m_lastStampWorld    = WeakObjectHandle{};
            m_worldTravelAnchor = false;
            // Under ProcessEventPre fallback, the first sample only anchors the baseline and never inflates game_ticks.
            return authoritativeFrameTick ? !hadPrior : false;
        }
        if (stamp != m_lastStamp) {
            m_lastStamp = stamp;
            return true;
        }
        return false;
    }

    const bool switchedKind  = (m_lastStampKind != StampKind::None && m_lastStampKind != StampKind::WorldTime);
    const bool switchedWorld = (!worldHandle.IsNull() && !m_lastStampWorld.IsNull() && worldHandle != m_lastStampWorld);
    if (m_worldTravelAnchor || switchedKind || switchedWorld) {
        m_lastStampKind     = StampKind::WorldTime;
        m_hasLastStamp      = true;
        m_lastStamp         = stamp;
        m_lastStampWorld    = worldHandle;
        m_worldTravelAnchor = false;
        return false;
    }
    if (!m_hasLastStamp) {
        m_lastStampKind  = StampKind::WorldTime;
        m_hasLastStamp   = true;
        m_lastStamp      = stamp;
        m_lastStampWorld = worldHandle;
        return authoritativeFrameTick;
    }
    if (stamp != m_lastStamp) {
        m_lastStamp      = stamp;
        m_lastStampWorld = worldHandle;
        return true;
    }
    return false;
}

void EngineGtController::ProcessQueuedWork(bool allowVerify) {
    if (!m_refl || !m_sink || m_unloadAbortCurrentGtOp) return;
    if (m_hasDeferredRestore) {
        if (!m_sink || m_sink->BeforeEngineRestoreOnGameThread(0)) {
            FlushDeferredRestore();
        }
        if (m_unloadAbortCurrentGtOp) return;
    }

    bool appliedThisTick = false;
    for (int iter = 0; iter < 8; ++iter) {
        if (m_unloadAbortCurrentGtOp) return;
        GtWorkItem work{};
        {
            std::lock_guard lock(m_queueMu);
            if (m_workQueue.empty()) break;
            work = std::move(m_workQueue.front());
            m_workQueue.pop_front();
            m_hasQueuedWorkAtomic.store(!m_workQueue.empty(), std::memory_order_release);
        }

        if (work.action == GtWorkItem::Action::Restore) {
            m_activeRestoreSessionId = work.sessionId;
            if (m_sink && !m_sink->BeforeEngineRestoreOnGameThread(work.sessionId)) {
                if (m_hasSavedState || m_hasDeferredRestore) {
                    MergeSavedIntoDeferredLockedOnGt();
                    SyncAtomicFlags();
                }
                continue;
            }
            if (work.sessionId == 0 || m_appliedSession == work.sessionId) {
                RestoreEngineStateSyncOnGameThread();
                ResetPendingHandshakeState();
            } else if (m_hasDeferredRestore) {
                FlushDeferredRestore();
            }
        } else if (work.action == GtWorkItem::Action::SyncGusDisplay) {
            if (m_postRestoreGusGuard.snap.valid && !m_hasSavedState && !m_hasDeferredRestore) {
                if (SweepPostRestoreGusGuardOnce()) {
                    m_postRestoreGusGuard.remainingTicks = std::max(m_postRestoreGusGuard.remainingTicks, 6);
                    m_postRestoreGusGuard.deadlineMs     = std::max(m_postRestoreGusGuard.deadlineMs, GetTickCount64() + 1500u);
                }
            }
            {
                std::lock_guard lock(m_queueMu);
                const uint32_t cur = m_pendingSyncGusCount.load(std::memory_order_relaxed);
                if (cur > 0u) m_pendingSyncGusCount.store(cur - 1u, std::memory_order_release);
            }
            SyncAtomicFlags();
            if (work.doneSignal && work.doneSignal->hEvt) {
                SetEvent(static_cast<HANDLE>(work.doneSignal->hEvt));
            }
        } else if (work.action == GtWorkItem::Action::ProbeHdr) {
            const LiveCaptureStatusSnapshot st = m_sink->QueryLiveStatus();
            if (st.state == "starting" && st.sessionId == work.sessionId) {
                std::string detHdr = DetectEngineHdrColorSpace(m_refl->FindKismetSystemLibraryCdo(), st);
                m_sink->SubmitEngineAck(work.sessionId, true, "", detHdr);
            }
        } else if (work.action == GtWorkItem::Action::Apply) {
            if (m_sink->IsSessionStarting(work.sessionId)) {
                ResetPendingHandshakeState();
                ClearUserDisplayTakeover();
                m_activeRestoreSessionId = 0;
                m_appliedSession = work.sessionId;
                ParsedEngineOptions opts{};
                if (!ParseOptionsJson(work.optionsJson, opts)) {
                    m_sink->SubmitEngineAck(m_appliedSession, false, "invalid_engine_options_json", "");
                    RestoreEngineStateSyncOnGameThread();
                    ResetPendingHandshakeState();
                    continue;
                }
                ActiveVerification av{};
                bool transientWorld = false;
                std::string err;
                if (PrepareDeterministicOnGameThread(opts, av, transientWorld, err)) {
                    m_activeVerify       = std::move(av);
                    m_hasPendingVerify   = true;
                    m_pendingVerifyTicks = 0;
                    m_verifyDeadlineMs   = (m_activeVerify.opts.asyncResTimeoutMs > 0)
                        ? (GetTickCount64() + m_activeVerify.opts.asyncResTimeoutMs)
                        : 0;
                    m_skipConfirmTicks   = allowVerify ? 0 : 1;
                    m_lastVerifyReason.clear();
                    appliedThisTick      = true;
                } else if (transientWorld) {
                    RestoreEngineStateSyncOnGameThread();
                    m_pendingApplyOpts   = std::move(opts);
                    m_hasPendingApply    = true;
                    m_pendingApplyTicks  = 1;
                    appliedThisTick      = true;
                } else {
                    m_sink->SubmitEngineAck(m_appliedSession, false, err, "");
                    RestoreEngineStateSyncOnGameThread();
                    ResetPendingHandshakeState();
                }
            }
        }
    }

    // Retry deferred `apply` when worldCtx was transiently nil mid-map-load (up to 8 ticks).
    if (m_unloadAbortCurrentGtOp) return;
    if (allowVerify && m_hasPendingApply && !appliedThisTick) {
        if (!m_sink->IsSessionStarting(m_appliedSession)) {
            RestoreEngineStateSyncOnGameThread();
            ResetPendingHandshakeState();
        } else {
            ++m_pendingApplyTicks;
            ActiveVerification av{};
            bool transientWorld = false;
            std::string err;
            if (PrepareDeterministicOnGameThread(m_pendingApplyOpts, av, transientWorld, err)) {
                m_hasPendingApply    = false;
                m_pendingApplyTicks  = 0;
                m_activeVerify       = std::move(av);
                m_hasPendingVerify   = true;
                m_pendingVerifyTicks = 0;
                m_verifyDeadlineMs   = (m_activeVerify.opts.asyncResTimeoutMs > 0)
                    ? (GetTickCount64() + m_activeVerify.opts.asyncResTimeoutMs)
                    : 0;
                m_lastVerifyReason.clear();
                appliedThisTick      = true;
            } else if (transientWorld && m_pendingApplyTicks < 8) {
                RestoreEngineStateSyncOnGameThread();
            } else {
                std::string finalErr = transientWorld ? "world_context_unavailable_for_console_apply" : err;
                m_sink->SubmitEngineAck(m_appliedSession, false, finalErr, "");
                RestoreEngineStateSyncOnGameThread();
                ResetPendingHandshakeState();
            }
        }
    }

    // Cross-frame verification gate: NEVER verify on the apply tick (`!appliedThisTick`) so UEngine steps at least once!
    if (m_unloadAbortCurrentGtOp) return;
    if (allowVerify && m_hasPendingVerify && !appliedThisTick) {
        if (m_skipConfirmTicks > 0) {
            --m_skipConfirmTicks;
        } else {
            ++m_pendingVerifyTicks;
            std::string reason;
            if (VerifyActiveHandshake(m_pendingVerifyTicks, reason)) {
                // Undo any deferred `UGameEngine::OnViewportResized` write into `UGameUserSettings` as soon
                // as the resized SwapChain is verified (keeping `origGusDisplay` intact for stop-time restore too).
                if (m_hasSavedState && m_savedState.origGusDisplay.valid && !m_unloadAbortCurrentGtOp) {
                    void* gusCdoNow = m_refl->FindGameUserSettingsCdo();
                    if (m_refl->IsValidObject(gusCdoNow)) {
                        GusDisplaySnapshot cur{};
                        int tw = 0, th = 0, ow = 0, oh = 0;
                        if (!m_savedState.activeSetResCmd.empty()) ParseWxH(m_savedState.activeSetResCmd, tw, th);
                        if ((tw <= 0 || th <= 0) && m_savedState.tempWinW > 0 && m_savedState.tempWinH > 0) {
                            tw = m_savedState.tempWinW;
                            th = m_savedState.tempWinH;
                        }
                        if (!m_savedState.origResCmd.empty()) ParseWxH(m_savedState.origResCmd, ow, oh);
                        if (m_refl->SnapshotGusDisplaySettings(gusCdoNow, cur) &&
                            IsLiveGusUserThirdResolution(cur, m_savedState.origGusDisplay, tw, th, ow, oh))
                        {
                            RecordUserDisplayTakeover(m_appliedSession, cur);
                            m_savedState.origGusDisplay = GusDisplaySnapshot{};
                            m_savedState.origResCmd.clear();
                        } else {
                            (void)m_refl->RestoreGusDisplaySettings(gusCdoNow, m_savedState.origGusDisplay);
                        }
                    }
                }
                auto lagVer = m_refl->ReadCvarFloat(m_refl->FindKismetSystemLibraryCdo(), L"r.OneFrameThreadLag");
                const bool lagOk = lagVer.has_value() ? (std::fabs(*lagVer) <= 0.001) : m_activeVerify.oneFrameLagZeroVerified;
                m_oneFrameLagZeroVerifiedAtomic.store(lagOk, std::memory_order_release);
                m_oneFrameLagVerifiedSidAtomic.store(m_appliedSession, std::memory_order_release);
                const bool ackAccepted = m_sink->SubmitEngineAck(m_appliedSession, true, "", m_activeVerify.detectedHdrCs);
                m_hasPendingVerify   = false;
                m_pendingVerifyTicks = 0;
                m_skipConfirmTicks   = 0;
                m_lastVerifyReason.clear();
                if (!ackAccepted) {
                    RestoreEngineStateSyncOnGameThread();
                    ResetPendingHandshakeState();
                }
            } else {
                m_lastVerifyReason = reason.empty() ? "verification_failed" : reason;
                const bool useMonotonicResDeadline =
                    (m_verifyDeadlineMs > 0 && m_lastVerifyReason == "swapchain_res_pending");
                const bool timedOut = useMonotonicResDeadline
                    ? (GetTickCount64() >= m_verifyDeadlineMs)
                    : (m_pendingVerifyTicks >= 8);
                if (timedOut) {
                    m_sink->SubmitEngineAck(m_appliedSession, false, m_lastVerifyReason, "");
                    RestoreEngineStateSyncOnGameThread();
                    ResetPendingHandshakeState();
                }
            }
        }
    }

    // Brief post-restore sweep to undo any delayed `UGameEngine::OnViewportResized` fired after
    // `ApplyDisplayMode` restore or `CaptureWindowSession::EndSession()`. Zero overhead once expired.
    if (!m_unloadAbortCurrentGtOp && m_postRestoreGusGuard.snap.valid &&
        !m_hasSavedState && !m_hasDeferredRestore)
    {
        if (SweepPostRestoreGusGuardOnce()) {
            if (allowVerify) {
                --m_postRestoreGusGuard.remainingTicks;
            }
            if (m_postRestoreGusGuard.remainingTicks <= 0 || GetTickCount64() >= m_postRestoreGusGuard.deadlineMs) {
                if (m_unloadAbortCurrentGtOp || m_deferredExitRestorePending) {
                    // F-P2-09: Re-entrant unload coincided with final guard sweep; keep m_postRestoreGusGuard
                    // intact so ScopedGtOpDepth::~ScopedGtOpDepth() sweeps and promotes it cleanly on unwind!
                } else {
                    if (!m_postRestoreGusGuard.lastWriteOk) {
                        PromotePostRestoreGusGuardToDeferredOnGt();
                    }
                    ClearPostRestoreGusGuard();
                    SyncAtomicFlags();
                }
            }
        }
    }
}

void EngineGtController::DispatchGtTick(bool isNewFrame) {
    if (isNewFrame && m_sink) {
        m_sink->NotifyGameTick();
    }
    ProcessQueuedWork(isNewFrame);
}

bool EngineGtController::OnGameThreadCallback(bool authoritativeFrameTick, double nowClockSec) {
    if (!m_refl || !m_sink) return false;
    ScopedGtOpDepth opGuard(*this);
    const bool forceDrain = m_forceImmediateDrain.exchange(false, std::memory_order_acq_rel);
    const bool urgent = forceDrain || m_hasQueuedWorkAtomic.load(std::memory_order_acquire);
    const bool fullResolve = urgent || m_hasDeferredRestore || m_hasPendingApply ||
                             m_hasPendingVerify || m_postRestoreGusGuard.snap.valid;
    if (authoritativeFrameTick && !fullResolve && !m_hasSavedState && !m_sink->HasActiveCaptureSession())
    {
        // Idle authoritative EngineTick/ViewportTick: skip UE4SS reflection scans while keeping `game_ticks` live.
        m_lastStampKind     = StampKind::None;
        m_hasLastStamp      = false;
        m_lastStamp         = 0.0;
        m_lastStampWorld    = WeakObjectHandle{};
        m_worldTravelAnchor = false;
        m_lastStepClockSec  = nowClockSec;
        m_sink->NotifyGameTick();
        return true;
    }
    double stamp = 0.0;
    StampKind kind = StampKind::None;
    WeakObjectHandle worldHandle{};

    // A duplicate PE needs only the global stamp. Preserve first-sample anchoring,
    // the frozen-clock safety drain and full world validation on every advance.
    const bool drainDue = m_lastStepClockSec < 0.0 || nowClockSec - m_lastStepClockSec >= 0.25;
    const bool missing = m_frameContext.retryAfter > nowClockSec &&
                         m_frameContext.stampOnlyCtx.IsNull() && m_frameContext.activePc.IsNull();
    const bool sampleFirst = !authoritativeFrameTick && !urgent && !drainDue &&
                             (missing || (m_hasLastStamp && m_lastStampKind == StampKind::EngineFrame));
    std::optional<int64_t> sampled;
    if (sampleFirst) {
        sampled = ReadEngineFrameCount();
        if (missing && sampled == m_frameContext.missingFrame) return false;
        if (sampled && m_hasLastStamp && m_lastStampKind == StampKind::EngineFrame &&
            static_cast<double>(*sampled) == m_lastStamp) return false;
    }
    // Apply/Verify/Restore independently rediscover their targets when actually dispatched.
    const bool useCache = authoritativeFrameTick ? !fullResolve : !urgent && !drainDue;
    if (QueryWorldFrameStamp(stamp, kind, worldHandle, useCache, sampleFirst ? &sampled : nullptr, nowClockSec)) {
        if (EvaluateFrameStampAdvance(stamp, kind, worldHandle, authoritativeFrameTick)) {
            m_lastStepClockSec = nowClockSec;
            DispatchGtTick(true);
            return true;
        } else if (forceDrain || (nowClockSec - m_lastStepClockSec >= 0.25) || m_lastStepClockSec < 0.0) {
            // Frozen-timestamp or post-travel anchor safety drain (work-only: game_ticks & verify do NOT advance!).
            m_lastStepClockSec = nowClockSec;
            DispatchGtTick(false);
        }
        return false;
    } else if (authoritativeFrameTick) {
        // EngineTickPre / GameViewportClientTickPre natively fire once per engine frame even when UWorld is nil mid-travel.
        m_worldTravelAnchor = false;
        m_lastStepClockSec  = nowClockSec;
        DispatchGtTick(true);
        return true;
    } else {
        // ProcessEventPre fallback without a confirmed frame stamp: drain apply/restore only, never inflate game_ticks!
        if (forceDrain || (nowClockSec - m_lastStepClockSec >= 0.25) || m_lastStepClockSec < 0.0) {
            m_lastStepClockSec = nowClockSec;
            DispatchGtTick(false);
        }
        return false;
    }
}

} // namespace uecap
