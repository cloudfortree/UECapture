#include "qpc_clock.h"
#include "d3d12_backend.h"
#include "simd_pack.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace uecap {

namespace {

// Streamline programming guide 5.3 (`IID_SlGetNativeInterface`): QueryInterface returns one owned reference.
ComPtr<IUnknown> RegistrationInterface(IUnknown* obj) {
    constexpr GUID nativeId{0xadec44e2, 0x61f0, 0x45c3, {0xad,0x9f,0x1b,0x37,0x37,0x92,0x84,0xff}};
    ComPtr<IUnknown> native;
    if (obj && (FAILED(obj->QueryInterface(nativeId, reinterpret_cast<void**>(native.GetAddressOf()))) || !native))
        native = obj;
    return native;
}

ComPtr<ID3D12CommandQueue> UnwrapD3D12Queue(IUnknown* queueOrProxy) {
    if (!queueOrProxy) return nullptr;
    ComPtr<IUnknown> base = RegistrationInterface(queueOrProxy);
    ComPtr<ID3D12CommandQueue> q;
    if (!base || FAILED(base.As(&q))) return nullptr;
    return q;
}

ComPtr<ID3D12Device> UnwrapD3D12Device(IUnknown* devOrProxy) {
    if (!devOrProxy) return nullptr;
    ComPtr<IUnknown> base = RegistrationInterface(devOrProxy);
    ComPtr<ID3D12Device> dev;
    if (!base || FAILED(base.As(&dev))) return nullptr;
    return dev;
}

// The cookie belongs to the unwrapped native DXGI object, so proxy & native pointers share one cookie
// and a recycled COM address cannot inherit a creation proof.
uint64_t SwapChainCookie(IDXGISwapChain* sc) {
    ComPtr<IDXGISwapChain> nativeSc = D3D12Backend::UnwrapSwapChain(sc);
    if (!nativeSc) return 0;
    static constexpr GUID id{0x4d111355,0xc8b4,0x4b5b,{0x8b,0xdb,0xd0,0x41,0x96,0xc0,0x66,0x45}};
    static std::atomic<uint64_t> sequence{0};
    uint64_t cookie = 0;
    UINT size = sizeof(cookie);
    if (SUCCEEDED(nativeSc->GetPrivateData(id, &size, &cookie)) && size == sizeof(cookie) && cookie) return cookie;
    cookie = ++sequence;
    return SUCCEEDED(nativeSc->SetPrivateData(id, sizeof(cookie), &cookie)) ? cookie : 0;
}

thread_local bool captureSubmission = false;

// Trivial zero-initialized TLS (`constinit`: zero dynamic TLS constructor/destructor in dynamically loaded DLL!)
struct ThreadPresentWitness {
    bool                active       = false;
    IUnknown*           targetDevId  = nullptr;
    ID3D12CommandQueue* dxgiQueue    = nullptr; // Owned ref (+1) when non-null; ONLY populated from System32\dxgi.dll!
    bool                dxgiConflict = false;
};
constinit thread_local ThreadPresentWitness g_dxgiPresentWitness{};

void ClearWitnessTls() {
    if (g_dxgiPresentWitness.dxgiQueue) {
        g_dxgiPresentWitness.dxgiQueue->Release();
        g_dxgiPresentWitness.dxgiQueue = nullptr;
    }
    g_dxgiPresentWitness = ThreadPresentWitness{};
}

IUnknown* CanonicalIdentity(IUnknown* obj) {
    if (!obj) return nullptr;
    ComPtr<IUnknown> base = RegistrationInterface(obj);
    IUnknown* raw = base ? base.Get() : obj;
    IUnknown* unk = nullptr;
    if (SUCCEEDED(raw->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&unk))) && unk) {
        unk->Release();
        return unk;
    }
    return raw;
}

uint64_t QpcUs() { return QpcMicroseconds(); }

DXGI_FORMAT CleanDxgiFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:  return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:  return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return fmt;
    }
}

DXGI_COLOR_SPACE_TYPE DefaultSwapChainColorSpace(IDXGISwapChain* rawSc) {
    ComPtr<IDXGISwapChain> sc = D3D12Backend::UnwrapSwapChain(rawSc);
    if (!sc) return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    DXGI_SWAP_CHAIN_DESC sd{};
    if (FAILED(sc->GetDesc(&sd))) return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    const DXGI_FORMAT fmt = CleanDxgiFormat(sd.BufferDesc.Format);
    if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        // DXGI flip-model default for FP16 swapchains is linear scRGB (`G10_P709`).
        return DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
    }
    // `UC-2`: NEVER infer `G2084_P2020` for `R10G10B10A2_UNORM` from `IDXGIOutput6::GetDesc1()`!
    // When Windows System HDR ("Use HDR") is enabled on the desktop, `IDXGIOutput6::GetDesc1()` reports
    // `G2084_P2020` for EVERY SDR window on that monitor, while UE4/UE5 default to 10-bit SDR (`R10G10B10A2_UNORM`,
    // `r.DefaultBackBufferPixelFormat=4`) whose DXGI creation default is `RGB_FULL_G22_NONE_P709`.
    // True HDR10 PQ is established via intercepted `SetColorSpace1`, UE `r.HDR.EnableHDROutput`, or `source_color_space`.
    return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
}

} // namespace

ComPtr<IDXGISwapChain> D3D12Backend::UnwrapSwapChain(IDXGISwapChain* sc) {
    if (!sc) return nullptr;
    ComPtr<IUnknown> base = RegistrationInterface(sc);
    ComPtr<IDXGISwapChain> out;
    if (!base || FAILED(base.As(&out)) || !out) out = sc;
    return out;
}

ComPtr<ID3D12Device> D3D12Backend::UnwrapSwapChainD3D12Device(IDXGISwapChain* sc) {
    ComPtr<IDXGISwapChain> nativeSc = UnwrapSwapChain(sc);
    if (!nativeSc) return nullptr;
    ComPtr<IUnknown> rawDev;
    if (FAILED(nativeSc->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(rawDev.GetAddressOf()))) || !rawDev) {
        if (!sc || sc == nativeSc.Get() || FAILED(sc->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(rawDev.GetAddressOf()))) || !rawDev) {
            return nullptr;
        }
    }
    return UnwrapD3D12Device(rawDev.Get());
}

const char* D3D12Backend::QueueProofKindName(QueueProofKind k) {
    switch (k) {
        case QueueProofKind::CreationHook:      return "creation_hook";
        case QueueProofKind::ResizeBuffers1:    return "resize_buffers1";
        case QueueProofKind::DxgiPresent:       return "dxgi_present_queue";
        case QueueProofKind::CadenceSoleActive: return "cadence_sole_active";
        case QueueProofKind::Ambiguous:         return "ambiguous_multi_active_direct_queues";
        default:                                return "unproven";
    }
}

D3D12Backend::QueueProofKind D3D12Backend::EffectiveProofKindLocked(const SwapQueueEntry& e, bool disableDxgiWitness) const {
    if (e.queueProven) {
        return e.proofKind;
    }
    if (!disableDxgiWitness && !e.witnessConflict) {
        const UINT cnt = std::clamp<UINT>(e.bufferCount, 1u, kMaxSwapBuffers);
        const uint32_t fullMask = (cnt >= 32u) ? 0xFFFFFFFFu : ((1u << cnt) - 1u);
        if (e.witnessedMask != 0 && (e.witnessedMask & fullMask) == fullMask) {
            return QueueProofKind::DxgiPresent;
        }
        const uintptr_t modBase = m_dxgiModBase.load(std::memory_order_acquire);
        const uintptr_t modEnd  = m_dxgiModEnd.load(std::memory_order_acquire);
        if (m_queueSignalHookActive.load(std::memory_order_acquire) && modBase != 0 && modBase < modEnd && e.unwitnessedPresents < 16) {
            return QueueProofKind::Unproven;
        }
    }
    return e.cadenceKind;
}

void D3D12Backend::SyncLastQueueProofMode(QueueProofKind k) {
    // Fast path (`PERF-07`): avoid exclusive lock + std::string assignment when proof state is unchanged.
    const uint8_t code = static_cast<uint8_t>(k);
    if (m_lastQueueProofKind.exchange(code, std::memory_order_acq_rel) == code) {
        return;
    }
    const char* name = QueueProofKindName(k);
    AcquireSRWLockExclusive(&m_metaLock);
    m_lastQueueProofMode = name;
    ReleaseSRWLockExclusive(&m_metaLock);
}

D3D12Backend::D3D12Backend() {
    m_presentWaitEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_workerWaitEvt  = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_resizeWaitEvt  = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_retireWaitEvt  = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_slotFreeEvt    = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

D3D12Backend::~D3D12Backend() {
    Shutdown();
    if (m_presentWaitEvt) { CloseHandle(m_presentWaitEvt); m_presentWaitEvt = nullptr; }
    if (m_workerWaitEvt)  { CloseHandle(m_workerWaitEvt);  m_workerWaitEvt  = nullptr; }
    if (m_resizeWaitEvt)  { CloseHandle(m_resizeWaitEvt);  m_resizeWaitEvt  = nullptr; }
    if (m_retireWaitEvt)  { CloseHandle(m_retireWaitEvt);  m_retireWaitEvt  = nullptr; }
    if (m_slotFreeEvt)    { CloseHandle(m_slotFreeEvt);    m_slotFreeEvt    = nullptr; }
}

bool D3D12Backend::CheckFenceDoneLocked(ID3D12Fence* fence, uint64_t targetVal) {
    if (targetVal == 0) return true;
    if (!fence) return false;
    const uint64_t cur = fence->GetCompletedValue();
    if (cur == UINT64_MAX) {
        ComPtr<ID3D12Device> owner;
        HRESULT r = SUCCEEDED(fence->GetDevice(IID_PPV_ARGS(&owner))) ? owner->GetDeviceRemovedReason() : S_OK;
        if (FAILED(r)) m_deviceRemovedHr.store(r, std::memory_order_relaxed);
        return FAILED(r);
    }
    return cur >= targetVal;
}

bool D3D12Backend::WaitFenceBoundedLocked(ID3D12Fence* fence, uint64_t targetVal, HANDLE dedicatedEvt, DWORD timeoutMs) {
    if (CheckFenceDoneLocked(fence, targetVal)) return true;
    if (!fence || timeoutMs == 0 || !dedicatedEvt) return false;
    if (FAILED(fence->SetEventOnCompletion(targetVal, dedicatedEvt))) {
        return CheckFenceDoneLocked(fence, targetVal);
    }
    const auto deadline = GetTickCount64() + timeoutMs;
    for (;;) {
        const auto now = GetTickCount64();
        const auto remaining = static_cast<DWORD>(now < deadline ? deadline - now : 0);
        const auto result = WaitForSingleObject(dedicatedEvt, remaining);
        if (CheckFenceDoneLocked(fence, targetVal)) return true;
        // A registration from an earlier timed-out wait can signal this event first.
        if (result != WAIT_OBJECT_0 || !remaining) return false;
    }
}

bool D3D12Backend::WaitForBackbufferLocked(DWORD timeoutMs) {
    if (!m_lastBbDirectFv || !m_device || FAILED(m_device->GetDeviceRemovedReason())) return true;
    if (m_unknownBackbufferCompletion && m_boundQueue)
        m_unknownBackbufferCompletion = FAILED(m_boundQueue->Signal(m_directFence, m_lastBbDirectFv));
    return WaitFenceBoundedLocked(m_directFence, m_lastBbDirectFv, m_resizeWaitEvt, timeoutMs);
}

D3D12Backend::SwapQueueEntry* D3D12Backend::FindOrCreateEntryLocked(IDXGISwapChain* sc, IUnknown* deviceIdentity) {
    IUnknown* identity = CanonicalIdentity(sc);
    const auto cookie = SwapChainCookie(sc);
    if (!cookie || !deviceIdentity) return nullptr;
    SwapQueueEntry* entry = nullptr;
    for (auto& row : m_scMap) {
        if (row.scIdentity == identity) {
            if (row.cookie == cookie && row.devIdentity == deviceIdentity) return &row;
            if (row.resizeDepth) return nullptr;
            entry = &row;
            break;
        }
        if (!row.resizeDepth && (!entry || !row.scIdentity || (entry->scIdentity && row.generation < entry->generation)))
            entry = &row;
    }
    if (!entry) return nullptr;
    if (entry->defaultQueue) entry->defaultQueue->Release();
    for (auto* q : entry->bufferQueues) if (q) q->Release();
    for (auto* q : entry->witnessedQueues) if (q) q->Release();
    *entry = {};
    entry->scIdentity = identity;
    entry->devIdentity = deviceIdentity;
    entry->cookie = cookie;
    entry->generation = ++m_swapGeneration;
    return entry;
}

void D3D12Backend::RegisterSwapChainQueue(IDXGISwapChain* swapChain, IUnknown* deviceOrQueue) {
    ComPtr<ID3D12CommandQueue> queue = UnwrapD3D12Queue(deviceOrQueue);
    ComPtr<IDXGISwapChain> sc = UnwrapSwapChain(swapChain);
    ComPtr<ID3D12Device> device = UnwrapSwapChainD3D12Device(sc.Get());
    ComPtr<IUnknown> rawQueueDev;
    DXGI_SWAP_CHAIN_DESC desc{};
    if (!queue || !sc || !device || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
        FAILED(sc->GetDesc(&desc)) ||
        FAILED(queue->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(rawQueueDev.GetAddressOf()))) || !rawQueueDev)
        return;
    ComPtr<ID3D12Device> queueDevice = UnwrapD3D12Device(rawQueueDev.Get());
    if (!queueDevice || CanonicalIdentity(queueDevice.Get()) != CanonicalIdentity(device.Get()))
        return;
    bool synced = false;
    AcquireSRWLockExclusive(&m_mapLock);
    if (auto* entry = FindOrCreateEntryLocked(sc.Get(), CanonicalIdentity(device.Get()))) {
        if (entry->defaultQueue) entry->defaultQueue->Release();
        for (auto*& q : entry->bufferQueues) if (q) { q->Release(); q = nullptr; }
        for (auto*& q : entry->witnessedQueues) if (q) { q->Release(); q = nullptr; }
        entry->witnessedMask = 0;
        entry->unwitnessedPresents = 0;
        entry->witnessConflict = false;
        entry->defaultQueue = queue.Detach();
        entry->bufferCount = std::min<UINT>(desc.BufferCount, kMaxSwapBuffers);
        entry->queueProven = true;
        entry->proofKind = QueueProofKind::CreationHook;
        entry->generation = ++m_swapGeneration;
        synced = true;
    }
    ReleaseSRWLockExclusive(&m_mapLock);
    if (synced) SyncLastQueueProofMode(QueueProofKind::CreationHook);
}

void D3D12Backend::UpdateResizeBuffers1Queues(
    IDXGISwapChain*  swapChain,
    UINT             bufCount,
    const UINT*      nodeMasks,
    IUnknown* const* ppQueues)
{
    if (!swapChain || !ppQueues) return;
    ComPtr<IDXGISwapChain> sc = UnwrapSwapChain(swapChain);
    ComPtr<ID3D12Device> device = UnwrapSwapChainD3D12Device(sc.Get());
    DXGI_SWAP_CHAIN_DESC desc{};
    if (!sc || !device || FAILED(sc->GetDesc(&desc))) return;
    const UINT count = bufCount ? bufCount : desc.BufferCount;
    IUnknown* devId = CanonicalIdentity(device.Get());
    ComPtr<ID3D12CommandQueue> queues[kMaxSwapBuffers];
    for (UINT b = 0; b < std::min(count, kMaxSwapBuffers); ++b) {
        queues[b] = UnwrapD3D12Queue(ppQueues[b]);
        ComPtr<IUnknown> rawQueueDev;
        if (!queues[b] || queues[b]->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
            FAILED(queues[b]->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(rawQueueDev.GetAddressOf()))) || !rawQueueDev)
        {
            queues[b].Reset();
            continue;
        }
        ComPtr<ID3D12Device> queueDev = UnwrapD3D12Device(rawQueueDev.Get());
        if (!queueDev || CanonicalIdentity(queueDev.Get()) != devId) {
            queues[b].Reset();
        }
    }
    bool synced = false;
    AcquireSRWLockExclusive(&m_mapLock);
    if (auto* entry = FindOrCreateEntryLocked(sc.Get(), devId)) {
        auto& e = *entry;
        if (e.defaultQueue) { e.defaultQueue->Release(); e.defaultQueue = nullptr; }
        for (auto*& wq : e.witnessedQueues) if (wq) { wq->Release(); wq = nullptr; }
        e.witnessedMask = 0;
        e.unwitnessedPresents = 0;
        e.witnessConflict = false;
        e.bufferCount = std::min(count, kMaxSwapBuffers);
        for (UINT b = 0; b < kMaxSwapBuffers; ++b) {
            if (e.bufferQueues[b]) e.bufferQueues[b]->Release();
            e.bufferQueues[b] = queues[b].Detach();
            e.nodeMasks[b] = b < e.bufferCount && nodeMasks ? nodeMasks[b] : 1;
        }
        e.queueProven = true;
        e.proofKind = QueueProofKind::ResizeBuffers1;
        e.generation = ++m_swapGeneration;
        synced = true;
    }
    ReleaseSRWLockExclusive(&m_mapLock);
    if (synced) SyncLastQueueProofMode(QueueProofKind::ResizeBuffers1);
}

void D3D12Backend::SetSwapChainColorSpace(IDXGISwapChain* swapChain, DXGI_COLOR_SPACE_TYPE colorSpace) {
    ComPtr<IDXGISwapChain> sc = UnwrapSwapChain(swapChain);
    ComPtr<ID3D12Device> device = UnwrapSwapChainD3D12Device(sc.Get());
    if (!sc || !device) return;
    AcquireSRWLockExclusive(&m_mapLock);
    if (auto* entry = FindOrCreateEntryLocked(sc.Get(), CanonicalIdentity(device.Get()))) {
        entry->colorSpace         = colorSpace;
        entry->colorSpaceExplicit = true;
        entry->colorSpaceProbed   = true;
    }
    ReleaseSRWLockExclusive(&m_mapLock);
}

bool D3D12Backend::HasExplicitSwapChainColorSpace(IDXGISwapChain* swapChain) const {
    ComPtr<IDXGISwapChain> sc = UnwrapSwapChain(swapChain);
    if (!sc) return false;
    IUnknown* scId = CanonicalIdentity(sc.Get());
    bool explicitCs = false;
    AcquireSRWLockShared(&m_mapLock);
    for (int i = 0; i < 16; ++i) {
        if (m_scMap[i].scIdentity == scId) {
            explicitCs = m_scMap[i].colorSpaceExplicit;
            break;
        }
    }
    ReleaseSRWLockShared(&m_mapLock);
    return explicitCs;
}

DXGI_COLOR_SPACE_TYPE D3D12Backend::GetSwapChainColorSpace(IDXGISwapChain* swapChain) {
    ComPtr<IDXGISwapChain> sc = UnwrapSwapChain(swapChain);
    if (!sc) return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    IUnknown* scId = CanonicalIdentity(sc.Get());
    DXGI_COLOR_SPACE_TYPE cs = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    bool needProbe = false;
    AcquireSRWLockShared(&m_mapLock);
    for (int i = 0; i < 16; ++i) {
        if (m_scMap[i].scIdentity == scId) {
            cs        = m_scMap[i].colorSpace;
            needProbe = !m_scMap[i].colorSpaceExplicit && !m_scMap[i].colorSpaceProbed;
            break;
        }
    }
    ReleaseSRWLockShared(&m_mapLock);

    if (needProbe) {
        const DXGI_COLOR_SPACE_TYPE probed = DefaultSwapChainColorSpace(sc.Get());
        AcquireSRWLockExclusive(&m_mapLock);
        for (int i = 0; i < 16; ++i) {
            if (m_scMap[i].scIdentity == scId) {
                if (!m_scMap[i].colorSpaceExplicit) {
                    m_scMap[i].colorSpace = probed;
                    cs = probed;
                } else {
                    cs = m_scMap[i].colorSpace;
                }
                m_scMap[i].colorSpaceProbed = true;
                break;
            }
        }
        ReleaseSRWLockExclusive(&m_mapLock);
    }
    return cs;
}

void D3D12Backend::SetSessionEngineColorSpace(DXGI_COLOR_SPACE_TYPE colorSpace) {
    AcquireSRWLockExclusive(&m_ringLock);
    m_sessOpts.engineDetectedColorSpace = colorSpace;
    ReleaseSRWLockExclusive(&m_ringLock);
}

void D3D12Backend::SetDxgiModuleRange(uintptr_t baseAddr, uintptr_t endAddr) {
    m_dxgiModBase.store(baseAddr, std::memory_order_release);
    m_dxgiModEnd.store(endAddr, std::memory_order_release);
}

void D3D12Backend::SetQueueSignalHookActive(bool active) {
    m_queueSignalHookActive.store(active, std::memory_order_release);
}

bool D3D12Backend::NeedsDxgiPresentWitness(IDXGISwapChain* rawSwapChain, uint64_t& outGeneration, UINT& outPrePresentBbIdx) {
    outGeneration      = 0;
    outPrePresentBbIdx = 0;
    const uintptr_t modBase = m_dxgiModBase.load(std::memory_order_acquire);
    const uintptr_t modEnd  = m_dxgiModEnd.load(std::memory_order_acquire);
    if (!rawSwapChain || !m_queueSignalHookActive.load(std::memory_order_acquire) ||
        modBase == 0 || modBase >= modEnd ||
        m_disableDxgiWitness.load(std::memory_order_acquire))
    {
        return false;
    }
    ComPtr<IDXGISwapChain> sc = UnwrapSwapChain(rawSwapChain);
    if (!sc) return false;
    IUnknown* scId = CanonicalIdentity(sc.Get());

    uint64_t gen1 = 0;
    bool needInitBufCount = false;
    bool candidate = false;
    AcquireSRWLockShared(&m_mapLock);
    for (int i = 0; i < 16; ++i) {
        if (m_scMap[i].scIdentity == scId) {
            const auto& e = m_scMap[i];
            if (e.resizeDepth == 0 && !e.queueProven && !e.witnessConflict && e.unwitnessedPresents < 16 && e.generation != 0) {
                gen1 = e.generation;
                if (e.bufferCount == 0) {
                    needInitBufCount = true;
                    candidate        = true;
                } else {
                    const UINT cnt = std::min<UINT>(e.bufferCount, kMaxSwapBuffers);
                    const uint32_t fullMask = (cnt >= 32u) ? 0xFFFFFFFFu : ((1u << cnt) - 1u);
                    if ((e.witnessedMask & fullMask) != fullMask) {
                        candidate = true;
                    }
                }
            }
            break;
        }
    }
    ReleaseSRWLockShared(&m_mapLock);
    if (!candidate) return false;

    if (needInitBufCount) {
        DXGI_SWAP_CHAIN_DESC sd{};
        if (FAILED(sc->GetDesc(&sd)) || sd.BufferCount == 0) return false;
        bool initialized = false;
        AcquireSRWLockExclusive(&m_mapLock);
        for (int i = 0; i < 16; ++i) {
            if (m_scMap[i].scIdentity == scId) {
                auto& e = m_scMap[i];
                if (e.resizeDepth == 0 && e.generation == gen1 && !e.queueProven && e.bufferCount == 0) {
                    e.bufferCount = std::min<UINT>(sd.BufferCount, kMaxSwapBuffers);
                    initialized   = true;
                }
                break;
            }
        }
        ReleaseSRWLockExclusive(&m_mapLock);
        if (!initialized) return false;
    }

    ComPtr<IDXGISwapChain3> sc3;
    if (FAILED(sc->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(sc3.GetAddressOf()))) || !sc3) {
        return false;
    }
    const UINT bbIdx = sc3->GetCurrentBackBufferIndex();

    // Re-verify under `m_mapLock` that NO `ResizeBuffers` / `ResizeBuffers1` started or completed while querying `bbIdx`,
    // guaranteeing `(outGeneration, outPrePresentBbIdx, e.bufferCount)` belong to the exact same swapchain generation!
    bool verified = false;
    AcquireSRWLockShared(&m_mapLock);
    for (int i = 0; i < 16; ++i) {
        if (m_scMap[i].scIdentity == scId) {
            const auto& e = m_scMap[i];
            if (e.resizeDepth == 0 && e.generation == gen1 && !e.queueProven && !e.witnessConflict &&
                e.unwitnessedPresents < 16 && e.bufferCount > 0 && bbIdx < e.bufferCount)
            {
                const UINT cnt = std::min<UINT>(e.bufferCount, kMaxSwapBuffers);
                const uint32_t fullMask = (cnt >= 32u) ? 0xFFFFFFFFu : ((1u << cnt) - 1u);
                if ((e.witnessedMask & fullMask) != fullMask) {
                    outGeneration      = gen1;
                    outPrePresentBbIdx = bbIdx;
                    verified           = true;
                }
            }
            break;
        }
    }
    ReleaseSRWLockShared(&m_mapLock);
    return verified;
}

void D3D12Backend::BeginDxgiPresentWitness(ID3D12Device* dev) {
    ClearWitnessTls();
    if (!dev) return;
    g_dxgiPresentWitness.active      = true;
    g_dxgiPresentWitness.targetDevId = CanonicalIdentity(dev);
}

void D3D12Backend::RecordDxgiPresentQueueWitness(ID3D12CommandQueue* rawQueue, const void* callerRetAddr) {
    if (!g_dxgiPresentWitness.active || captureSubmission || !rawQueue) return;

    // Strictly accept ONLY `ID3D12CommandQueue::Signal` calls originating directly inside `System32\dxgi.dll`!
    // Non-DXGI `Signal` calls (e.g., overlays or auxiliary queues) lack backbuffer ownership proof and are ignored.
    const uintptr_t retAddr = reinterpret_cast<uintptr_t>(callerRetAddr);
    const uintptr_t modBase = m_dxgiModBase.load(std::memory_order_relaxed);
    const uintptr_t modEnd  = m_dxgiModEnd.load(std::memory_order_relaxed);
    if (modBase == 0 || modBase >= modEnd || retAddr < modBase || retAddr >= modEnd) return;

    ComPtr<ID3D12CommandQueue> q = UnwrapD3D12Queue(rawQueue);
    if (!q) return;
    const D3D12_COMMAND_QUEUE_DESC qd = q->GetDesc();
    if (qd.Type != D3D12_COMMAND_LIST_TYPE_DIRECT || qd.NodeMask > 1) return;

    ComPtr<IUnknown> rawQDev;
    if (FAILED(q->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(rawQDev.GetAddressOf()))) || !rawQDev) return;
    ComPtr<ID3D12Device> qDev = UnwrapD3D12Device(rawQDev.Get());
    if (!qDev || CanonicalIdentity(qDev.Get()) != g_dxgiPresentWitness.targetDevId) return;

    IUnknown* qIdent = CanonicalIdentity(q.Get());
    if (!g_dxgiPresentWitness.dxgiConflict) {
        if (!g_dxgiPresentWitness.dxgiQueue) {
            q.Get()->AddRef();
            g_dxgiPresentWitness.dxgiQueue = q.Get();
        } else if (CanonicalIdentity(g_dxgiPresentWitness.dxgiQueue) != qIdent) {
            g_dxgiPresentWitness.dxgiQueue->Release();
            g_dxgiPresentWitness.dxgiQueue    = nullptr;
            g_dxgiPresentWitness.dxgiConflict = true;
        }
    }
}

void D3D12Backend::EndDxgiPresentWitness(
    IDXGISwapChain* swapChain,
    ID3D12Device*   dev,
    UINT            prePresentBbIdx,
    uint64_t        expectedGeneration,
    HRESULT         presentHr)
{
    ComPtr<ID3D12CommandQueue> dxgiQ;
    dxgiQ.Attach(g_dxgiPresentWitness.dxgiQueue);
    g_dxgiPresentWitness.dxgiQueue = nullptr;

    const bool dxgiConflict = g_dxgiPresentWitness.dxgiConflict;
    g_dxgiPresentWitness    = ThreadPresentWitness{};

    if (!swapChain || !dev || expectedGeneration == 0 || prePresentBbIdx >= kMaxSwapBuffers) return;
    if (presentHr != S_OK && presentHr != DXGI_STATUS_OCCLUDED) return;

    ComPtr<IDXGISwapChain> sc = UnwrapSwapChain(swapChain);
    ComPtr<ID3D12Device> unwrappedDev = UnwrapD3D12Device(dev);
    if (!sc || !unwrappedDev) return;
    IUnknown* scId  = CanonicalIdentity(sc.Get());
    IUnknown* devId = CanonicalIdentity(unwrappedDev.Get());

    bool hasEff = false;
    QueueProofKind effKind = QueueProofKind::Unproven;
    const bool disableWitness = m_disableDxgiWitness.load(std::memory_order_acquire);

    AcquireSRWLockExclusive(&m_mapLock);
    for (auto& e : m_scMap) {
        if (e.scIdentity != scId || e.devIdentity != devId) continue;
        // Guard against concurrent `ResizeBuffers` / `ResizeBuffers1` invalidating pre-Present `bbIdx` (and NEVER overwrite `e.bufferCount` here!):
        if (e.resizeDepth == 0 && e.generation == expectedGeneration && !e.queueProven &&
            e.bufferCount > 0 && prePresentBbIdx < e.bufferCount)
        {
            if (dxgiConflict) {
                e.witnessConflict = true;
            } else if (dxgiQ) {
                e.unwitnessedPresents = 0;
                if (e.witnessedQueues[prePresentBbIdx]) {
                    if (CanonicalIdentity(e.witnessedQueues[prePresentBbIdx]) != CanonicalIdentity(dxgiQ.Get())) {
                        e.witnessConflict = true;
                    }
                } else {
                    e.witnessedQueues[prePresentBbIdx] = dxgiQ.Detach();
                    e.witnessedMask |= (1u << prePresentBbIdx);
                }
            } else if (e.unwitnessedPresents < 64) {
                ++e.unwitnessedPresents;
            }
            effKind = EffectiveProofKindLocked(e, disableWitness);
            hasEff  = true;
        }
        break;
    }
    ReleaseSRWLockExclusive(&m_mapLock);
    if (hasEff) SyncLastQueueProofMode(effKind);
}

void D3D12Backend::NotifyExecuteCommandLists(ID3D12CommandQueue* rawQueue, UINT count,
    ID3D12CommandList* const* lists, ExecuteFn original) {
    if (captureSubmission || !count || !rawQueue || rawQueue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        original(rawQueue, count, lists);
        return;
    }
    ComPtr<ID3D12CommandQueue> unwrappedQ = UnwrapD3D12Queue(rawQueue);
    ID3D12CommandQueue* queue = unwrappedQ ? unwrappedQ.Get() : rawQueue;
    AcquireSRWLockExclusive(&m_mapLock);
    auto it = std::find_if(m_seenQueues.begin(), m_seenQueues.end(), [queue](const auto& q) { return q.queue == queue; });
    if (it == m_seenQueues.end()) {
        // Prune stale queues whose devices were removed or cap tracked list at 32 entries (`P2 #4`)
        for (auto qit = m_seenQueues.begin(); qit != m_seenQueues.end();) {
            ComPtr<ID3D12Device> qdev;
            if (!qit->queue || FAILED(qit->queue->GetDevice(IID_PPV_ARGS(&qdev))) || !qdev || FAILED(qdev->GetDeviceRemovedReason())) {
                if (qit->queue) qit->queue->Release();
                qit = m_seenQueues.erase(qit);
            } else {
                ++qit;
            }
        }
        if (m_seenQueues.size() >= 32) {
            auto oldestIt = std::min_element(m_seenQueues.begin(), m_seenQueues.end(),
                [](const SeenDirectQueue& a, const SeenDirectQueue& b) { return a.lastSeenTick < b.lastSeenTick; });
            if (oldestIt != m_seenQueues.end()) {
                for (auto& e : m_scMap) {
                    if (e.candidateQueue == oldestIt->queue) {
                        e.candidateQueue  = nullptr;
                        e.candidateStreak = 0;
                        if (e.cadenceKind == QueueProofKind::CadenceSoleActive) e.cadenceKind = QueueProofKind::Unproven;
                    }
                }
                if (oldestIt->queue) oldestIt->queue->Release();
                m_seenQueues.erase(oldestIt);
            }
        }
        ComPtr<ID3D12Device> device;
        if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&device))) && device && SUCCEEDED(device->GetDeviceRemovedReason())) {
            auto& seen = m_seenQueues.emplace_back();
            seen.queue = queue;
            queue->AddRef();
            seen.devIdentity = CanonicalIdentity(device.Get());
            seen.nodeMask = queue->GetDesc().NodeMask;
            seen.lastSeenTick = ++m_seenSeq;
        }
    } else {
        it->lastSeenTick = ++m_seenSeq;
    }
    ReleaseSRWLockExclusive(&m_mapLock);
    original(rawQueue, count, lists);
}

void D3D12Backend::ObservePresentForQueueProof(IDXGISwapChain* swapChain, bool syncGlobalStatus) {
    ComPtr<IDXGISwapChain> sc = UnwrapSwapChain(swapChain);
    ComPtr<ID3D12Device> device = UnwrapSwapChainD3D12Device(sc.Get());
    if (!sc || !device) return;
    IUnknown* scId  = CanonicalIdentity(sc.Get());
    IUnknown* devId = CanonicalIdentity(device.Get());

    uint64_t preGen = 0;
    bool preResizing = false;
    AcquireSRWLockShared(&m_mapLock);
    for (const auto& row : m_scMap) {
        if (row.scIdentity == scId && row.devIdentity == devId) {
            preGen      = row.generation;
            preResizing = (row.resizeDepth > 0);
            break;
        }
    }
    ReleaseSRWLockShared(&m_mapLock);
    if (preResizing) return;

    DXGI_SWAP_CHAIN_DESC desc{};
    const bool hasDesc = SUCCEEDED(sc->GetDesc(&desc));
    const bool disableWitness = m_disableDxgiWitness.load(std::memory_order_acquire);
    QueueProofKind effKind = QueueProofKind::Unproven;
    bool hasEff = false;
    AcquireSRWLockExclusive(&m_mapLock);
    auto* entry = FindOrCreateEntryLocked(sc.Get(), devId);
    if (!entry) { ReleaseSRWLockExclusive(&m_mapLock); return; }
    auto& e = *entry;
    if (e.resizeDepth == 0 && (preGen == 0 || e.generation == preGen)) {
        if (!e.queueProven) {
            if (e.bufferCount == 0 && hasDesc && desc.BufferCount > 0) {
                e.bufferCount = std::min<UINT>(desc.BufferCount, kMaxSwapBuffers);
            }
            unsigned active = 0;
            ID3D12CommandQueue* sole = nullptr;
            for (auto& q : m_seenQueues) {
                if (q.devIdentity == devId && q.lastSeenTick > e.windowSeq) {
                    ++active;
                    sole = q.queue;
                }
            }
            if (active == 1 && sole->GetDesc().NodeMask <= 1) {
                if (e.candidateQueue != sole) e.candidateStreak = 0;
                e.candidateQueue = sole;
                e.candidateStreak = std::min(e.candidateStreak + 1, 3u);
                e.cadenceKind = e.candidateStreak >= 3 ? QueueProofKind::CadenceSoleActive : QueueProofKind::Unproven;
            } else {
                e.candidateQueue = nullptr;
                e.candidateStreak = 0;
                e.cadenceKind = active >= 2 ? QueueProofKind::Ambiguous : QueueProofKind::Unproven;
            }
        }
        e.windowSeq = m_seenSeq;
        effKind = EffectiveProofKindLocked(e, disableWitness);
        hasEff  = true;
    }
    ReleaseSRWLockExclusive(&m_mapLock);
    if (syncGlobalStatus && hasEff) SyncLastQueueProofMode(effKind);
}

D3D12Backend::QueueProofKind D3D12Backend::GetQueueProofKindByIdentity(IUnknown* scId) const {
    if (scId) {
        const bool disableWitness = m_disableDxgiWitness.load(std::memory_order_acquire);
        AcquireSRWLockShared(&m_mapLock);
        for (int i = 0; i < 16; ++i) {
            if (m_scMap[i].scIdentity == scId) {
                const QueueProofKind k = EffectiveProofKindLocked(m_scMap[i], disableWitness);
                ReleaseSRWLockShared(&m_mapLock);
                return k;
            }
        }
        ReleaseSRWLockShared(&m_mapLock);
        return QueueProofKind::Unproven;
    }
    return static_cast<QueueProofKind>(m_lastQueueProofKind.load(std::memory_order_acquire));
}

uint64_t D3D12Backend::GetSwapChainResizeGeneration(IUnknown* scId) const {
    if (!scId) return 0;
    AcquireSRWLockShared(&m_mapLock);
    for (int i = 0; i < 16; ++i) {
        if (m_scMap[i].scIdentity == scId) {
            const uint64_t gen = m_scMap[i].generation;
            ReleaseSRWLockShared(&m_mapLock);
            return gen;
        }
    }
    ReleaseSRWLockShared(&m_mapLock);
    return 0;
}

bool D3D12Backend::QuerySwapChainStateByIdentity(
    IUnknown* scId, uint64_t& outGen, DXGI_COLOR_SPACE_TYPE& outCs, bool& outCsExplicit, bool& outIsResizing) const
{
    if (!scId) return false;
    AcquireSRWLockShared(&m_mapLock);
    for (int i = 0; i < 16; ++i) {
        if (m_scMap[i].scIdentity == scId) {
            outGen        = m_scMap[i].generation;
            outCs         = m_scMap[i].colorSpace;
            outCsExplicit = m_scMap[i].colorSpaceExplicit;
            outIsResizing = (m_scMap[i].resizeDepth > 0);
            ReleaseSRWLockShared(&m_mapLock);
            return true;
        }
    }
    ReleaseSRWLockShared(&m_mapLock);
    return false;
}

std::string D3D12Backend::GetQueueProofModeByIdentity(IUnknown* scId) const {
    if (scId) {
        return QueueProofKindName(GetQueueProofKindByIdentity(scId));
    }
    return GetQueueProofMode(nullptr);
}

std::string D3D12Backend::GetQueueProofMode(IDXGISwapChain* swapChain) const {
    if (swapChain) {
        IUnknown* scId = CanonicalIdentity(swapChain);
        const bool disableWitness = m_disableDxgiWitness.load(std::memory_order_acquire);
        AcquireSRWLockShared(&m_mapLock);
        for (int i = 0; i < 16; ++i) {
            if (m_scMap[i].scIdentity == scId) {
                const QueueProofKind k = EffectiveProofKindLocked(m_scMap[i], disableWitness);
                ReleaseSRWLockShared(&m_mapLock);
                return QueueProofKindName(k);
            }
        }
        ReleaseSRWLockShared(&m_mapLock);
    }
    AcquireSRWLockShared(&m_metaLock);
    std::string mode = m_lastQueueProofMode;
    ReleaseSRWLockShared(&m_metaLock);
    return mode;
}

ID3D12CommandQueue* D3D12Backend::ResolveQueueForSwapChain(
    IDXGISwapChain*        rawSc,
    ID3D12Device*          rawDev,
    UINT                   bbIdx,
    bool&                  outIsResizing,
    bool&                  outWarmupPending,
    uint64_t&              outScGen,
    DXGI_COLOR_SPACE_TYPE& outCs,
    char*                  errBuf,
    size_t                 errCap,
    QueueProofKind*        proof)
{
    outIsResizing    = false;
    outWarmupPending = false;
    outScGen         = 0;
    outCs            = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    ComPtr<IDXGISwapChain> sc = UnwrapSwapChain(rawSc);
    ComPtr<ID3D12Device> dev  = UnwrapD3D12Device(rawDev);
    if (!sc || !dev) {
        if (errBuf && errCap) std::snprintf(errBuf, errCap, "unregistered_swapchain_queue");
        return nullptr;
    }
    IUnknown* scId   = CanonicalIdentity(sc.Get());
    IUnknown* devId  = CanonicalIdentity(dev.Get());

    // Probe late-attached HDR10 output colorspace once before acquiring shared map lock if not yet probed
    (void)GetSwapChainColorSpace(sc.Get());

    AcquireSRWLockShared(&m_mapLock);
    for (int i = 0; i < 16; ++i) {
        if (m_scMap[i].scIdentity == scId && m_scMap[i].devIdentity == devId) {
            outIsResizing = (m_scMap[i].resizeDepth > 0);
            outScGen      = m_scMap[i].generation;
            outCs         = ResolveEffectiveSourceColorSpace(
                                m_sessOpts.sourceColorSpaceOverride,
                                m_sessOpts.engineDetectedColorSpace,
                                m_scMap[i].colorSpace,
                                m_scMap[i].colorSpaceExplicit);
            const auto& e = m_scMap[i];
            const QueueProofKind effProof = EffectiveProofKindLocked(e, m_sessOpts.disableDxgiWitness);
            if (proof) *proof = effProof;
            ID3D12CommandQueue* q = nullptr;
            const char* reason = "unproven_swapchain_queue";
            if (effProof == QueueProofKind::CreationHook) {
                if (bbIdx < e.bufferCount) q = e.defaultQueue;
            } else if (effProof == QueueProofKind::ResizeBuffers1) {
                if (bbIdx < e.bufferCount && e.nodeMasks[bbIdx] <= 1) q = e.bufferQueues[bbIdx];
            } else if (!m_sessOpts.allowUnprovenLateQueue) {
                reason = "unproven_swapchain_queue";
            } else if (effProof == QueueProofKind::DxgiPresent) {
                if (bbIdx < e.bufferCount) q = e.witnessedQueues[bbIdx];
            } else if (effProof == QueueProofKind::CadenceSoleActive) {
                q = e.candidateQueue;
            } else if (effProof == QueueProofKind::Ambiguous) {
                reason = "ambiguous_multi_active_direct_queues";
            } else {
                outWarmupPending = true;
            }
            if (q && q->GetDesc().NodeMask > 1) q = nullptr;
            if (q) q->AddRef();
            if (!q && !outWarmupPending && errBuf && errCap) std::snprintf(errBuf, errCap, "%s", reason);
            ReleaseSRWLockShared(&m_mapLock);
            return q;
        }
    }
    ReleaseSRWLockShared(&m_mapLock);
    if (errBuf && errCap) std::snprintf(errBuf, errCap, "unregistered_swapchain_queue");
    return nullptr;
}

uint32_t D3D12Backend::GetAdapterVendorId() const {
    AcquireSRWLockShared(&m_metaLock);
    uint32_t v = m_caps.vendorId;
    ReleaseSRWLockShared(&m_metaLock);
    return v;
}

std::string D3D12Backend::GetAdapterName() const {
    AcquireSRWLockShared(&m_metaLock);
    std::string n = m_gpuName;
    ReleaseSRWLockShared(&m_metaLock);
    return n;
}

RuntimeGpuCapabilities D3D12Backend::GetCapabilities() const {
    AcquireSRWLockShared(&m_metaLock);
    RuntimeGpuCapabilities c = m_caps;
    ReleaseSRWLockShared(&m_metaLock);
    return c;
}

std::string D3D12Backend::GetZeroCopyEncoderSummary() const {
    AcquireSRWLockShared(&m_metaLock);
    std::string s = m_zeroCopySummary;
    ReleaseSRWLockShared(&m_metaLock);
    return s;
}

std::string D3D12Backend::GetZeroCopyFallbackReason() const {
    AcquireSRWLockShared(&m_metaLock);
    std::string s = m_zeroCopyFallbackReason;
    ReleaseSRWLockShared(&m_metaLock);
    return s;
}

std::string D3D12Backend::GetLastHarvestError() const {
    AcquireSRWLockShared(&m_ringLock);
    std::string s = m_lastHarvestError;
    ReleaseSRWLockShared(&m_ringLock);
    return s;
}

bool D3D12Backend::ProbeCapabilitiesFromSwapChain(IDXGISwapChain* rawSc) {
    ComPtr<IDXGISwapChain> sc = UnwrapSwapChain(rawSc);
    ComPtr<ID3D12Device> dev  = UnwrapSwapChainD3D12Device(sc.Get());
    if (!sc || !dev) return false;
    RuntimeGpuCapabilities caps = ProbeD3D12GpuCapabilities(dev.Get(), sc.Get());

    AcquireSRWLockExclusive(&m_metaLock);
    m_caps    = caps;
    m_gpuName = caps.adapterName;
    m_hasCaps.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&m_metaLock);
    return true;
}

bool D3D12Backend::WarmupDevice(ID3D12Device* dev, D3D12ComputePrepass& staged) {
    if (!dev) return false;
    IUnknown* id = CanonicalIdentity(dev);
    AcquireSRWLockShared(&m_ringLock);
    const bool cold = !m_sessionArmed && (!m_device || m_devIdent != id || !m_directFence || !m_zcReleaseFence);
    ReleaseSRWLockShared(&m_ringLock);
    if (!cold) return false;

    // Driver compilation can take seconds. Preserve individually available PSOs and diagnostics.
    std::string diag;
    staged.Initialize(dev, diag);
    return true;
}

void D3D12Backend::PublishWarmup(ID3D12Device* dev, D3D12ComputePrepass& staged) {
    AcquireSRWLockExclusive(&m_ringLock);
    if (!m_sessionArmed && SUCCEEDED(dev->GetDeviceRemovedReason()))
        EnsureInitializedLocked(dev, nullptr, nullptr, 0, &staged);
    ReleaseSRWLockExclusive(&m_ringLock);
}

bool D3D12Backend::BeginSession(const D3D12SessionOptions& opts, const PrewarmSwapChainHint* prewarmHint, HANDLE sessionStopEvt) {
    m_nvZeroCopy.Stop();

    AcquireSRWLockExclusive(&m_ringLock);
    ScavengeRetiredObjectsLocked();

    ++m_sessionGen;
    m_sessOpts             = opts;
    m_disableDxgiWitness.store(opts.disableDxgiWitness, std::memory_order_release);
    m_sessionStopEvt       = sessionStopEvt;
    m_harvestFailed = false;
    m_lastHarvestError.clear();
    m_sessionArmed         = true;
    m_deviceRemovedHr.store(S_OK);
    m_zeroCopyActive.store(false, std::memory_order_release);
    m_zeroCopyAttempted    = false;
    m_zeroCopyUsesCs       = false;
    m_zcIsHdr10Pq          = false;
    m_readbackCanvasLocked = false;
    m_readbackUseSemiPlanar= false;
    m_readbackSemiIs10Bit  = false;
    m_readbackVramZeroMode = false;
    m_readbackHdr10Pq      = false;
    m_lockedReadbackW      = 0;
    m_lockedReadbackH      = 0;

    m_usedCopyQueueInSession.store(false, std::memory_order_relaxed);
    m_usedSemiPlanarInSession.store(false, std::memory_order_relaxed);
    m_ringSkips.store(0, std::memory_order_relaxed);
    m_ringWaitSumUs.store(0, std::memory_order_relaxed);
    m_ringWaitMaxUs.store(0, std::memory_order_relaxed);
    m_zcHasPrev         = false;
    m_writeIdx = m_readIdx = m_inFlightCount = 0;

    AcquireSRWLockExclusive(&m_metaLock);
    m_zeroCopySummary.clear();
    m_zeroCopyFallbackReason.clear();
    ReleaseSRWLockExclusive(&m_metaLock);

    for (uint32_t i = 0; i < kMaxSlots; ++i) {
        m_slots[i].inFlight        = false;
        m_slots[i].handedToEncoder = false;
        if (m_slots[i].quarantined) {
            RecreateSlotCommandObjectsLocked(m_slots[i]);
        }
    }
    ScavengeRetiredObjectsLocked();

    // Safe Refcounted Device & Optional Eager Zero-Copy Pre-Warm (`Safety #6` + `Perf #B`: eliminates Frame-0 Present stall!)
    if (prewarmHint && prewarmHint->dev12 && prewarmHint->width >= 64 && prewarmHint->height >= 64) {
        char initErr[256]{};
        if (EnsureInitializedLocked(prewarmHint->dev12.Get(), nullptr, initErr, sizeof(initErr)) &&
            opts.allowEagerPrewarm && prewarmHint->canPrewarmEncoder &&
            simd::IsSupportedBackBufferFormat(prewarmHint->format))
        {
            const DXGI_COLOR_SPACE_TYPE effCs = ResolveEffectiveSourceColorSpace(
                opts.sourceColorSpaceOverride, opts.engineDetectedColorSpace,
                prewarmHint->colorSpace, prewarmHint->colorSpaceExplicit);
            std::string zcErr;
            if (!EnsureZeroCopyEncoderStartedLocked(prewarmHint->width, prewarmHint->height, prewarmHint->format, effCs, zcErr) && !zcErr.empty()) {
                AcquireSRWLockExclusive(&m_metaLock);
                m_zeroCopyFallbackReason = zcErr;
                ReleaseSRWLockExclusive(&m_metaLock);
            }
        }
    }

    ReleaseSRWLockExclusive(&m_ringLock);
    return true;
}

bool D3D12Backend::PrepareZeroCopyEncoder(const PrewarmSwapChainHint& prewarmHint) {
    if (!prewarmHint.dev12 || prewarmHint.width < 64 || prewarmHint.height < 64 ||
        !prewarmHint.canPrewarmEncoder || !simd::IsSupportedBackBufferFormat(prewarmHint.format))
    {
        return false;
    }
    AcquireSRWLockExclusive(&m_ringLock);
    if (!m_sessionArmed || m_zeroCopyAttempted || !m_sessOpts.wantZeroCopy) {
        const bool already = m_zeroCopyActive.load(std::memory_order_acquire);
        ReleaseSRWLockExclusive(&m_ringLock);
        return already;
    }
    if (m_sessOpts.requiredSourceWidth > 0 && m_sessOpts.requiredSourceHeight > 0 &&
        (prewarmHint.width != m_sessOpts.requiredSourceWidth || prewarmHint.height != m_sessOpts.requiredSourceHeight))
    {
        ReleaseSRWLockExclusive(&m_ringLock);
        return false;
    }
    char initErr[256]{};
    bool ok = false;
    if (EnsureInitializedLocked(prewarmHint.dev12.Get(), nullptr, initErr, sizeof(initErr)) && !m_gpuPoisoned) {
        const DXGI_COLOR_SPACE_TYPE effCs = ResolveEffectiveSourceColorSpace(
            m_sessOpts.sourceColorSpaceOverride, m_sessOpts.engineDetectedColorSpace,
            prewarmHint.colorSpace, prewarmHint.colorSpaceExplicit);
        std::string zcErr;
        ok = EnsureZeroCopyEncoderStartedLocked(prewarmHint.width, prewarmHint.height, prewarmHint.format, effCs, zcErr);
        if (!ok && !zcErr.empty()) {
            AcquireSRWLockExclusive(&m_metaLock);
            m_zeroCopyFallbackReason = zcErr;
            ReleaseSRWLockExclusive(&m_metaLock);
        }
    }
    ReleaseSRWLockExclusive(&m_ringLock);
    return ok;
}

void D3D12Backend::ResetPrewarmedZeroCopyIfIdle() {
    AcquireSRWLockExclusive(&m_ringLock);
    if (!m_sessionArmed || m_inFlightCount > 0) {
        ReleaseSRWLockExclusive(&m_ringLock);
        return;
    }
    const bool wasZc = m_zeroCopyActive.exchange(false, std::memory_order_acq_rel);
    m_zeroCopyAttempted = false;
    m_zeroCopyUsesCs    = false;
    m_zcIsHdr10Pq       = false;
    m_zcWidth           = 0;
    m_zcHeight          = 0;
    m_zcFormat          = DXGI_FORMAT_B8G8R8A8_UNORM;
    ReleaseSRWLockExclusive(&m_ringLock);
    if (wasZc) {
        m_nvZeroCopy.Stop(2000);
    }
    AcquireSRWLockExclusive(&m_metaLock);
    m_zeroCopySummary.clear();
    m_zeroCopyFallbackReason.clear();
    ReleaseSRWLockExclusive(&m_metaLock);
}

std::vector<IUnknown*>& D3D12Backend::IsolationObjectsLocked() {
    for (auto& batch : m_isolation)
        if (batch.device.Get() == m_device) return batch.objects;
    auto& batch = m_isolation.emplace_back();
    batch.device = m_device;
    return batch.objects;
}

void D3D12Backend::QuarantineBatchLocked(RingSlot& slot) {
    QuarantineSlotLocked(slot);
    auto& objects = IsolationObjectsLocked();
    for (IUnknown* retained : {static_cast<IUnknown*>(m_directFence), static_cast<IUnknown*>(m_copyFence),
            static_cast<IUnknown*>(m_zcReleaseFence), static_cast<IUnknown*>(m_boundQueue), static_cast<IUnknown*>(m_copyQueue)}) {
        if (retained) { retained->AddRef(); objects.push_back(retained); }
    }
    if (m_srcScratchTex) { objects.push_back(m_srcScratchTex); m_srcScratchTex = nullptr; }
    if (m_csUavOutTex) { objects.push_back(m_csUavOutTex); m_csUavOutTex = nullptr; }
    m_srcScratchW = m_srcScratchH = m_csUavOutW = m_csUavOutH = 0;
    m_compute.Quarantine(objects);
    m_gpuPoisoned = true;
}

void D3D12Backend::QuarantineSlotLocked(RingSlot& slot) {
    auto& m_quarantinedLeaks = IsolationObjectsLocked();
    // Detach any potentially in-flight GPU objects into `m_quarantinedLeaks` so they are NEVER prematurely Reset or Released (`Safety #3, #4`)!
    if (slot.directList)  { m_quarantinedLeaks.push_back(slot.directList);  slot.directList  = nullptr; }
    if (slot.directAlloc) { m_quarantinedLeaks.push_back(slot.directAlloc); slot.directAlloc = nullptr; }
    if (slot.copyList)    { m_quarantinedLeaks.push_back(slot.copyList);    slot.copyList    = nullptr; }
    if (slot.copyAlloc)   { m_quarantinedLeaks.push_back(slot.copyAlloc);   slot.copyAlloc   = nullptr; }
    if (slot.sharedTex)   { m_quarantinedLeaks.push_back(slot.sharedTex);   slot.sharedTex   = nullptr; }
    if (slot.localTex)    { m_quarantinedLeaks.push_back(slot.localTex);    slot.localTex    = nullptr; }
    if (slot.semiUavBuf)  { m_quarantinedLeaks.push_back(slot.semiUavBuf);  slot.semiUavBuf  = nullptr; }
    if (slot.readbackBuf) { m_quarantinedLeaks.push_back(slot.readbackBuf); slot.readbackBuf = nullptr; }
    slot.sharedW = slot.sharedH = slot.localW = slot.localH = 0;
    slot.semiUavCap = slot.bufCapacity = 0;
    slot.directFenceVal = slot.copyFenceVal = slot.readyFenceVal = slot.zcReleaseTargetFv = 0;
    slot.inFlight = slot.handedToEncoder = false;
    slot.quarantined = true;
}

bool D3D12Backend::RecreateSlotCommandObjectsLocked(RingSlot& slot) {
    if (!m_device) return false;
    if (!slot.directAlloc || !slot.directList) {
        if (slot.directList)  { slot.directList->Release();  slot.directList  = nullptr; }
        if (slot.directAlloc) { slot.directAlloc->Release(); slot.directAlloc = nullptr; }
        if (FAILED(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&slot.directAlloc))) ||
            !slot.directAlloc ||
            FAILED(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.directAlloc, nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&slot.directList))) ||
            !slot.directList)
        {
            if (slot.directList)  { slot.directList->Release();  slot.directList  = nullptr; }
            if (slot.directAlloc) { slot.directAlloc->Release(); slot.directAlloc = nullptr; }
            return false;
        }
        slot.directList->Close();
    }
    if (m_copyQueue && (!slot.copyAlloc || !slot.copyList)) {
        if (slot.copyList)  { slot.copyList->Release();  slot.copyList  = nullptr; }
        if (slot.copyAlloc) { slot.copyAlloc->Release(); slot.copyAlloc = nullptr; }
        if (SUCCEEDED(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&slot.copyAlloc))) &&
            slot.copyAlloc &&
            SUCCEEDED(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, slot.copyAlloc, nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&slot.copyList))) &&
            slot.copyList)
        {
            slot.copyList->Close();
        } else {
            if (slot.copyList)  { slot.copyList->Release();  slot.copyList  = nullptr; }
            if (slot.copyAlloc) { slot.copyAlloc->Release(); slot.copyAlloc = nullptr; }
        }
    }
    slot.quarantined = false;
    return true;
}

void D3D12Backend::CompleteSlotByIndex(uint32_t slotIdx, uint64_t expectedSessionGen, uint64_t releaseFv, bool quarantine) {
    AcquireSRWLockExclusive(&m_ringLock);
    if (slotIdx < kMaxSlots) {
        RingSlot& slot = m_slots[slotIdx];
        if (slot.sessionGen == expectedSessionGen) {
            if (quarantine) {
                if (slot.inFlight || slot.handedToEncoder) {
                    if (m_inFlightCount > 0) --m_inFlightCount;
                }
                QuarantineSlotLocked(slot);
            } else {
                if (releaseFv > slot.zcReleaseTargetFv) {
                    slot.zcReleaseTargetFv = releaseFv;
                }
                if (slot.inFlight || slot.handedToEncoder) {
                    slot.inFlight        = false;
                    slot.handedToEncoder = false;
                    if (m_inFlightCount > 0) --m_inFlightCount;
                }
            }
        }
    }
    ReleaseSRWLockExclusive(&m_ringLock);
    if (m_slotFreeEvt) SetEvent(m_slotFreeEvt);
}

bool D3D12Backend::EndSession(bool trimIdleVramPool) {
    AcquireSRWLockExclusive(&m_ringLock);
    m_sessionArmed = false;
    m_disableDxgiWitness.store(false, std::memory_order_release);
    const bool wasZc = m_zeroCopyActive.load(std::memory_order_acquire);
    ReleaseSRWLockExclusive(&m_ringLock);

    bool zcClean = true;
    if (wasZc) {
        zcClean = m_nvZeroCopy.Stop(15000) && !m_nvZeroCopy.HadQuarantinedSlots();
    } else {
        m_nvZeroCopy.Stop(2000);
    }

    AcquireSRWLockExclusive(&m_ringLock);
    m_zeroCopyActive.store(false, std::memory_order_release);
    if (trimIdleVramPool) {
        // Wait briefly, then `ReleaseSlotPayloadsLocked` checks `CheckFenceDoneLocked` per resource and moves any still-in-flight
        // buffer/texture into `m_retired` instead of destroying it (`Safety #3`)!
        WaitFenceBoundedLocked(m_directFence,    m_nextDirectFv,  m_retireWaitEvt, 1000);
        WaitFenceBoundedLocked(m_copyFence,      m_nextCopyFv,    m_retireWaitEvt, 1000);
        WaitFenceBoundedLocked(m_zcReleaseFence, m_nextReleaseFv, m_retireWaitEvt, 1000);
        ReleaseSlotPayloadsLocked(true);
    }
    ScavengeRetiredObjectsLocked();
    ReleaseSRWLockExclusive(&m_ringLock);
    return zcClean;
}

void D3D12Backend::RetireResourceLocked(IUnknown* obj, ID3D12Fence* fence, uint64_t fv) {
    if (!obj) return;
    if (CheckFenceDoneLocked(fence, fv)) {
        obj->Release();
        return;
    }
    if (!fence) { IsolationObjectsLocked().push_back(obj); return; }
    fence->AddRef();
    m_retired.push_back(RetiredObject{ obj, fence, fv });
}

void D3D12Backend::ScavengeRetiredObjectsLocked() {
    for (auto it = m_isolation.begin(); it != m_isolation.end();) {
        if (it->device && FAILED(it->device->GetDeviceRemovedReason())) {
            for (auto* obj : it->objects) obj->Release();
            it = m_isolation.erase(it);
        } else ++it;
    }
    size_t writePos = 0;
    for (size_t i = 0; i < m_retired.size(); ++i) {
        RetiredObject& r = m_retired[i];
        if (CheckFenceDoneLocked(r.fence, r.fenceVal)) {
            if (r.obj)   r.obj->Release();
            if (r.fence) r.fence->Release();
        } else {
            m_retired[writePos++] = r;
        }
    }
    m_retired.resize(writePos);
}

bool D3D12Backend::BindTimelineQueueLocked(ID3D12CommandQueue* candidateQueue) {
    if (!candidateQueue) return false;
    if (m_boundQueue == candidateQueue) return true;

    if (m_boundQueue && m_directFence && m_nextDirectFv > 0) {
        if (!WaitFenceBoundedLocked(m_directFence, m_nextDirectFv, m_retireWaitEvt, 1500)) {
            return false;
        }
    }
    if (m_boundQueue) m_boundQueue->Release();
    m_boundQueue = candidateQueue;
    m_boundQueue->AddRef();
    return true;
}

bool D3D12Backend::EnsureInitializedLocked(ID3D12Device* dev, IDXGISwapChain* sc, char* errBuf, size_t errCap,
                                           D3D12ComputePrepass* staged) {
    IUnknown* devId = CanonicalIdentity(dev);
    if (m_device && m_devIdent == devId && m_directFence && m_zcReleaseFence) {
        return true;
    }

    // A new adapter has its own fence numbering. Retain the old timeline until its
    // last backbuffer read completes, including between recording sessions.
    if (!WaitForBackbufferLocked(3000)) {
        if (errBuf && errCap) std::snprintf(errBuf, errCap, "previous_backbuffer_in_flight");
        return false;
    }
    ReleaseDeviceResourcesLocked(false);

    RuntimeGpuCapabilities caps = ProbeD3D12GpuCapabilities(dev, sc);
    AcquireSRWLockExclusive(&m_metaLock);
    m_caps    = caps;
    m_gpuName = caps.adapterName;
    m_hasCaps.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&m_metaLock);

    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&m_directFence))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&m_zcReleaseFence))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE,   __uuidof(ID3D12Fence), reinterpret_cast<void**>(&m_copyFence))))
    {
        if (errBuf && errCap) std::snprintf(errBuf, errCap, "D3D12 CreateFence failed");
        ReleaseDeviceResourcesLocked(false);
        return false;
    }

    if (caps.supportsCopyQueue) {
        D3D12_COMMAND_QUEUE_DESC cqd{};
        cqd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        dev->CreateCommandQueue(&cqd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&m_copyQueue));
    }

    std::string csErr;
    if (caps.supportsComputePrepass) {
        if (staged) m_compute.Swap(*staged);
        else m_compute.Initialize(dev, csErr);
    }

    m_gpuPoisoned = false;
    m_unknownBackbufferCompletion = false;
    m_device          = dev;
    m_device->AddRef();
    m_devIdent        = devId;
    m_nextDirectFv    = 0;
    m_lastBbDirectFv  = 0;
    m_nextCopyFv      = 0;
    m_nextReleaseFv   = 0;

    for (uint32_t i = 0; i < kMaxSlots; ++i) {
        if (!RecreateSlotCommandObjectsLocked(m_slots[i])) {
            if (errBuf && errCap) std::snprintf(errBuf, errCap, "CreateCommandList(DIRECT) failed");
            ReleaseDeviceResourcesLocked(false);
            return false;
        }
    }

    static_assert(kMaxSlots >= NvEncD3D12ZeroCopy::kMaxZeroCopySlots && kMaxSlots <= D3D12ComputePrepass::kTelemetrySlots);
    m_activeSlotCount = std::clamp<uint32_t>(caps.recommendedReadbackRingSlots, 3u, kMaxSlots);
    return true;
}

bool D3D12Backend::EnsureSharedTextureLocked(RingSlot& slot, uint32_t w, uint32_t h, DXGI_FORMAT fmt, std::string& outErr) {
    if (slot.sharedTex && slot.sharedW == w && slot.sharedH == h && slot.sharedFmt == fmt) {
        return true;
    }
    if (slot.sharedTex) {
        RetireResourceLocked(slot.sharedTex, m_zcReleaseFence, slot.zcReleaseTargetFv);
        slot.sharedTex = nullptr;
        m_compute.InvalidateDescriptorCache();
    }

    D3D12_HEAP_PROPERTIES defHeap{};
    defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC td{};
    td.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width            = w;
    td.Height           = h;
    td.DepthOrArraySize = 1;
    td.MipLevels        = 1;
    td.Format           = fmt;
    td.SampleDesc.Count = 1;
    td.Layout           = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    td.Flags            = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;

    HRESULT hr = m_device->CreateCommittedResource(
        &defHeap, D3D12_HEAP_FLAG_SHARED, &td, D3D12_RESOURCE_STATE_COMMON,
        nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&slot.sharedTex));
    if (FAILED(hr) || !slot.sharedTex) {
        char buf[128]{};
        std::snprintf(buf, sizeof(buf), "CreateCommittedResource(SHARED fmt=%d %ux%u) failed hr=0x%08X",
            static_cast<int>(fmt), w, h, static_cast<unsigned>(hr));
        outErr = buf;
        return false;
    }
    slot.sharedW   = w;
    slot.sharedH   = h;
    slot.sharedFmt = fmt;
    return true;
}

bool D3D12Backend::EnsureLocalTextureLocked(
    ID3D12Resource*&     tex,
    uint32_t&            curW,
    uint32_t&            curH,
    DXGI_FORMAT&         curFmt,
    uint32_t             w,
    uint32_t             h,
    DXGI_FORMAT          fmt,
    D3D12_RESOURCE_FLAGS flags,
    uint64_t             retireFv)
{
    if (tex && curW == w && curH == h && curFmt == fmt) {
        return true;
    }
    if (tex) {
        RetireResourceLocked(tex, m_directFence, retireFv);
        tex = nullptr;
        m_compute.InvalidateDescriptorCache();
    }

    if (!CanAllocateCaptureTexture(m_caps.adapterLuid, uint64_t(w) * h * simd::BytesPerPixel(fmt))) return false;
    D3D12_HEAP_PROPERTIES defHeap{};
    defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC td{};
    td.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width            = w;
    td.Height           = h;
    td.DepthOrArraySize = 1;
    td.MipLevels        = 1;
    td.Format           = fmt;
    td.SampleDesc.Count = 1;
    td.Layout           = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    td.Flags            = flags;

    if (FAILED(m_device->CreateCommittedResource(
            &defHeap, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON,
            nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&tex))) || !tex)
    {
        return false;
    }
    curW   = w;
    curH   = h;
    curFmt = fmt;
    return true;
}

bool D3D12Backend::EnsureSemiPlanarUavBufferLocked(RingSlot& slot, size_t bytesNeeded) {
    const size_t alignedBytes = (bytesNeeded + 255ULL) & ~255ULL;
    if (slot.semiUavBuf && slot.semiUavCap >= alignedBytes) {
        return true;
    }
    if (!CanAllocateCaptureTexture(m_caps.adapterLuid, alignedBytes)) return false;
    if (slot.semiUavBuf) {
        RetireResourceLocked(slot.semiUavBuf, slot.usedCopyQueue ? m_copyFence : m_directFence, slot.readyFenceVal);
        slot.semiUavBuf = nullptr;
        slot.semiUavCap = 0;
        m_compute.InvalidateDescriptorCache();
    }

    D3D12_HEAP_PROPERTIES defHeap{};
    defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC bd{};
    bd.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width            = alignedBytes;
    bd.Height           = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels        = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags            = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    if (FAILED(m_device->CreateCommittedResource(
            &defHeap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON,
            nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&slot.semiUavBuf))) || !slot.semiUavBuf)
    {
        return false;
    }
    slot.semiUavCap = alignedBytes;
    return true;
}

bool D3D12Backend::EnsureZeroCopyEncoderStartedLocked(
    uint32_t              srcW,
    uint32_t              srcH,
    DXGI_FORMAT           srcFmt,
    DXGI_COLOR_SPACE_TYPE colorSpace,
    std::string&          outErr)
{
    m_zeroCopyAttempted = true;

    RuntimeGpuCapabilities caps = GetCapabilities();
    if (!m_sessOpts.wantZeroCopy || !caps.supportsD3D12ZeroCopy) {
        outErr = !m_sessOpts.wantZeroCopy ? "disabled_by_request" : caps.zeroCopyGateReason;
        m_activeSlotCount = ComputeBudgetAwareRingSlots(caps, static_cast<size_t>(srcW) * srcH * 2, false, m_sessOpts.nvCfg.lowVram);
        return false;
    }
    if (m_sessOpts.needTelemetry && !m_compute.HasTelemetryPso()) {
        outErr = "telemetry_pso_unavailable_for_motion_trigger";
        m_activeSlotCount = ComputeBudgetAwareRingSlots(caps, static_cast<size_t>(srcW) * srcH * 2, false, m_sessOpts.nvCfg.lowVram);
        return false;
    }

    uint32_t targetW = srcW & ~1u;
    uint32_t targetH = srcH & ~1u;
    if (m_sessOpts.downscaleFactor == 2) {
        targetW = (targetW / 2) & ~1u;
        targetH = (targetH / 2) & ~1u;
    }
    if (m_sessOpts.lockedWidth >= 64 && m_sessOpts.lockedHeight >= 64) {
        targetW = m_sessOpts.lockedWidth & ~1u;
        targetH = m_sessOpts.lockedHeight & ~1u;
    }
    if (targetW < 128 || targetH < 128) {
        outErr = "dimensions_below_nvenc_minimum_128x128";
        m_activeSlotCount = ComputeBudgetAwareRingSlots(caps, static_cast<size_t>(targetW) * targetH * 4, false, m_sessOpts.nvCfg.lowVram);
        return false;
    }

    DXGI_FORMAT cleanFmt = CleanDxgiFormat(srcFmt);
    const bool allow10 = m_sessOpts.nvCfg.allow10Bit && (m_sessOpts.nvCfg.codec != "h264") && caps.supports10Bit;
    const simd::ColorPipelinePlan colorPlan = simd::NegotiateColorPlan(srcFmt, colorSpace, allow10, m_sessOpts.preserveHdr10Pq);

    const bool needsCompute =
        (cleanFmt == DXGI_FORMAT_B8G8R8A8_UNORM && !caps.uavStoreBgra8) ||
        colorPlan.needsHdrTonemap ||
        (cleanFmt == DXGI_FORMAT_R10G10B10A2_UNORM && !colorPlan.output10Bit) ||
        (targetW != srcW) || (targetH != srcH);

    if (needsCompute && !m_compute.HasConvertPso()) {
        outErr = "CS_Convert_unavailable(" + m_compute.GetInitDiag() + ")";
        m_activeSlotCount = ComputeBudgetAwareRingSlots(caps, static_cast<size_t>(targetW) * targetH * 4, false, m_sessOpts.nvCfg.lowVram);
        return false;
    }

    DXGI_FORMAT vramFmt = cleanFmt;
    if (needsCompute) {
        if (colorPlan.output10Bit && caps.uavStoreR10) {
            vramFmt = DXGI_FORMAT_R10G10B10A2_UNORM;
        } else if (!colorPlan.outputHdr10Pq && caps.uavStoreRgba8) {
            vramFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        } else if (!colorPlan.outputHdr10Pq && caps.uavStoreBgra8) {
            vramFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
        } else {
            outErr = "no_supported_typed_uav_store_format";
            return false;
        }
    }

    ZeroCopyEncodeFootprintHints zcHints{};
    const std::string& pOv  = m_sessOpts.nvCfg.presetOverride;
    const std::string& rcOv = m_sessOpts.nvCfg.rcOverride;
    const bool compactPreset = m_sessOpts.nvCfg.lowVram || m_sessOpts.nvCfg.qualityMode == "turbo_ull" ||
                               pOv == "p1" || pOv == "p2" || pOv == "p3";
    const bool effVbr = (rcOv == "vbr") ||
                        (rcOv.empty() && !m_sessOpts.nvCfg.lowVram && m_sessOpts.nvCfg.qualityMode != "turbo_ull" &&
                         !(m_sessOpts.nvCfg.qp == 0 && m_sessOpts.nvCfg.codec != "av1"));
    const bool effSpatialAq = (m_sessOpts.nvCfg.spatialAq == 1) || (m_sessOpts.nvCfg.spatialAq != 0 && effVbr);
    zcHints.quarterResOrHq   = !compactPreset || (m_sessOpts.nvCfg.multipassOverride == "qres") || effSpatialAq;
    zcHints.fullResMultipass = (m_sessOpts.nvCfg.multipassOverride == "fullres");
    zcHints.temporalAq       = (m_sessOpts.nvCfg.temporalAq == 1);
    zcHints.highChroma       = (m_sessOpts.nvCfg.chroma == "444" || m_sessOpts.nvCfg.chroma == "422");

    // Hard Real Session VRAM Budget Evaluation (`Perf #3`):
    // Accounts for ring + scratch + UAV + NVENC surface pool against live DXGI `Budget - CurrentUsage`!
    const SessionVramBudgetPlan budgetPlan = EvaluateSessionVramBudget(
        caps, srcW, srcH, simd::BytesPerPixel(cleanFmt), targetW, targetH,
        true, needsCompute, m_sessOpts.nvCfg.qualityMode == "master_uhq", m_sessOpts.nvCfg.lowVram, zcHints);

    if (!budgetPlan.canFitZeroCopy) {
        outErr = budgetPlan.note.empty() ? "insufficient_vram_budget_for_zerocopy" : budgetPlan.note;
        m_activeSlotCount = 3;
        return false;
    }

    const uint32_t zcSlots = std::clamp<uint32_t>(budgetPlan.ringSlots, 3u, NvEncD3D12ZeroCopy::kMaxZeroCopySlots);
    ID3D12Resource* ringPtrs[NvEncD3D12ZeroCopy::kMaxZeroCopySlots]{};
    for (uint32_t i = 0; i < zcSlots; ++i) {
        if (!EnsureSharedTextureLocked(m_slots[i], targetW, targetH, vramFmt, outErr)) {
            return false;
        }
        ringPtrs[i] = m_slots[i].sharedTex;
    }

    NvZeroCopyConfig zcfg   = m_sessOpts.nvCfg;
    zcfg.width              = targetW;
    zcfg.height             = targetH;
    zcfg.inputFormat        = vramFmt;
    zcfg.allow10Bit         = colorPlan.output10Bit && (vramFmt == DXGI_FORMAT_R10G10B10A2_UNORM);
    zcfg.isHdr10Pq          = colorPlan.outputHdr10Pq && zcfg.allow10Bit;
    zcfg.allowUhqLookahead  = budgetPlan.allowUhqLookahead;

    const uint64_t expectedGen = m_sessionGen;
    std::string summary;
    if (!m_nvZeroCopy.Start(
            m_device, caps, zcfg, m_sessOpts.modRoot, ringPtrs, zcSlots, m_directFence, m_zcReleaseFence,
            [this, expectedGen](uint32_t releasedSlot, uint64_t relFv, bool quarantine) {
                CompleteSlotByIndex(releasedSlot, expectedGen, relFv, quarantine);
            },
            summary, outErr))
    {
        m_activeSlotCount = ComputeBudgetAwareRingSlots(caps, static_cast<size_t>(targetW) * targetH * 2, false, m_sessOpts.nvCfg.lowVram);
        return false;
    }

    m_zeroCopyActive.store(true, std::memory_order_release);
    m_zeroCopyUsesCs  = needsCompute;
    m_zcIsHdr10Pq     = zcfg.isHdr10Pq;
    m_zcWidth         = targetW;
    m_zcHeight        = targetH;
    m_zcFormat        = vramFmt;
    m_activeSlotCount = zcSlots;

    AcquireSRWLockExclusive(&m_metaLock);
    m_zeroCopySummary = summary;
    m_zeroCopyFallbackReason = budgetPlan.note;
    ReleaseSRWLockExclusive(&m_metaLock);
    return true;
}

bool D3D12Backend::SubmitBackbufferLocked(IDXGISwapChain* sc, ID3D12Device* dev, UINT bbIdx,
    uint64_t generation, ID3D12CommandQueue* queue, RingSlot& slot, ID3D12Resource* bb,
    uint64_t& fv, char* error, size_t capacity) {
    // Exclude new game submissions until both directions of the GPU handoff have been queued.
    bool resizing = false, warming = false;
    DXGI_COLOR_SPACE_TYPE cs{};
    QueueProofKind proof = QueueProofKind::Unproven;
    ComPtr<ID3D12CommandQueue> checked;
    checked.Attach(ResolveQueueForSwapChain(sc, dev, bbIdx, resizing, warming, m_activeScGen, cs, error, capacity, &proof));
    bool ok = !resizing && checked.Get() == queue && generation == m_activeScGen;
    const bool late = proof == QueueProofKind::CadenceSoleActive;
    if (late && ok) {
        // Re-verify under `m_mapLock` that NO second DIRECT queue became active in this frame window (`Safety #2`),
        // WITHOUT injecting `Signal`/`Wait` onto unrelated peer queues (which could form a GPU circular wait if an
        // auxiliary queue is waiting on a post-Present game fence)!
        AcquireSRWLockExclusive(&m_mapLock);
        const auto identity = CanonicalIdentity(sc);
        uint64_t window = 0;
        SwapQueueEntry* entry = nullptr;
        for (auto& row : m_scMap) if (row.scIdentity == identity) { entry = &row; window = row.windowSeq; break; }
        for (const auto& peer : m_seenQueues) {
            if (peer.devIdentity != m_devIdent || peer.queue == queue) continue;
            if (peer.lastSeenTick > window) {
                if (entry) {
                    entry->cadenceKind     = QueueProofKind::Ambiguous;
                    entry->candidateStreak = 0;
                    entry->candidateQueue  = nullptr;
                }
                proof = QueueProofKind::Ambiguous;
                ok    = false;
                if (error && capacity) std::snprintf(error, capacity, "ambiguous_multi_active_direct_queues");
                break;
            }
        }
        ReleaseSRWLockExclusive(&m_mapLock);
    }
    if (ok) {
        ID3D12CommandList* lists[] = {slot.directList};
        captureSubmission = true;
        queue->ExecuteCommandLists(1, lists);
        captureSubmission = false;
        fv = ++m_nextDirectFv;
        if (FAILED(queue->Signal(m_directFence, fv))) {
            QuarantineBatchLocked(slot);
            // A second signal, if accepted, covers the already executed list.
            m_unknownBackbufferCompletion = FAILED(queue->Signal(m_directFence, fv));
            if (m_unknownBackbufferCompletion) {
                // Keep the source alive until a subsequent timeline marker covers this submission.
                bb->AddRef();
                RetireResourceLocked(bb, m_directFence, fv);
            }
            ok = false;
        }
        m_lastBbDirectFv = fv;
    }
    SyncLastQueueProofMode(proof);
    return ok;
}

bool D3D12Backend::EnqueuePresentCopy(
    IDXGISwapChain*           rawSwapChain,
    uint64_t                  frameIndex,
    int64_t                   captureQpcUs,
    bool                      strictNoDrop,
    HANDLE                    workerWakeEvt,
    uint64_t&                 outCopySubmitUs,
    bool&                     outWarmupPending,
    char*                     errBuf,
    size_t                    errCap,
    const PresentObservation* obs,
    EnqueueSourceFeedback*    outSourceFeedback)
{
    outWarmupPending = false;
    if (outSourceFeedback) *outSourceFeedback = EnqueueSourceFeedback{};
    uint64_t t0 = QpcUs();
    ComPtr<IDXGISwapChain> unwrappedSc;
    IDXGISwapChain* swapChain = nullptr;
    ComPtr<ID3D12Device> dev;
    // Reuse call-stack PresentObservation (`PERF-12`) to avoid duplicate COM unwrap & GetDevice roundtrips.
    if (obs && obs->unwrappedSwapChain && obs->device12) {
        swapChain = obs->unwrappedSwapChain;
        dev = obs->device12;
    } else {
        unwrappedSc = UnwrapSwapChain(rawSwapChain);
        swapChain = unwrappedSc.Get();
        dev = UnwrapSwapChainD3D12Device(swapChain);
    }
    if (!swapChain || !dev) {
        return false;
    }

    HRESULT removed = dev->GetDeviceRemovedReason();
    if (FAILED(removed)) {
        m_deviceRemovedHr.store(removed, std::memory_order_relaxed);
        if (errBuf && errCap) std::snprintf(errBuf, errCap, "D3D12 DeviceRemoved (0x%08X)", static_cast<unsigned>(removed));
        return false;
    }

    ComPtr<IDXGISwapChain3> sc3;
    if (FAILED(swapChain->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(sc3.GetAddressOf()))) || !sc3) {
        return false;
    }
    UINT bbIdx = sc3->GetCurrentBackBufferIndex();

    bool isResizing   = false;
    uint64_t scGen    = 0;
    DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    ComPtr<ID3D12CommandQueue> directQueue;
    directQueue.Attach(ResolveQueueForSwapChain(swapChain, dev.Get(), bbIdx, isResizing, outWarmupPending, scGen, colorSpace, errBuf, errCap));
    if (!directQueue || isResizing) {
        return false;
    }

    AcquireSRWLockExclusive(&m_ringLock);
    ScavengeRetiredObjectsLocked();

    ComPtr<ID3D12CommandQueue> checked;
    checked.Attach(ResolveQueueForSwapChain(swapChain, dev.Get(), bbIdx, isResizing, outWarmupPending, m_activeScGen, colorSpace, errBuf, errCap));
    if (isResizing || scGen != m_activeScGen || checked.Get() != directQueue.Get() ||
        bbIdx != sc3->GetCurrentBackBufferIndex() ||
        !m_sessionArmed || !EnsureInitializedLocked(dev.Get(), swapChain, errBuf, errCap) || m_gpuPoisoned || !BindTimelineQueueLocked(directQueue.Get())) {
        if (!m_sessionArmed && errBuf && errCap && errBuf[0] == '\0') {
            std::snprintf(errBuf, errCap, "session_stopping");
        }
        ReleaseSRWLockExclusive(&m_ringLock);
        return false;
    }

    ComPtr<ID3D12Resource> backBuffer;
    if (FAILED(swapChain->GetBuffer(bbIdx, __uuidof(ID3D12Resource), reinterpret_cast<void**>(backBuffer.GetAddressOf()))) || !backBuffer) {
        ReleaseSRWLockExclusive(&m_ringLock);
        return false;
    }

    D3D12_RESOURCE_DESC bbDesc = backBuffer->GetDesc();
    if (!simd::IsSupportedBackBufferFormat(bbDesc.Format) || bbDesc.Width < 2 || bbDesc.Height < 2) {
        backBuffer.Reset();
        ReleaseSRWLockExclusive(&m_ringLock);
        return false;
    }

    // Strict source-size contract (`PERF-29`): reuse already-read `bbDesc` & locked `scGen` (zero extra GetDesc/lock),
    // failing closed BEFORE Zero-Copy or Readback canvas locking so mid-session snap-backs can NEVER be silently scaled.
    auto checkStrictSourceSizeLocked = [&](uint32_t actualW, uint32_t actualH, uint64_t gen) -> bool {
        if (outSourceFeedback) {
            outSourceFeedback->srcW = actualW;
            outSourceFeedback->srcH = actualH;
            outSourceFeedback->resizeGeneration = gen;
            outSourceFeedback->sourceSizeMismatch = false;
        }
        if (m_sessOpts.requiredSourceWidth > 0 && m_sessOpts.requiredSourceHeight > 0 &&
            (actualW != m_sessOpts.requiredSourceWidth || actualH != m_sessOpts.requiredSourceHeight))
        {
            if (outSourceFeedback) outSourceFeedback->sourceSizeMismatch = true;
            if (errBuf && errCap) {
                std::snprintf(errBuf, errCap, "source_size_mismatch: expected %ux%u, got %ux%u",
                    m_sessOpts.requiredSourceWidth, m_sessOpts.requiredSourceHeight, actualW, actualH);
            }
            return false;
        }
        return true;
    };
    if (!checkStrictSourceSizeLocked(static_cast<uint32_t>(bbDesc.Width), bbDesc.Height, scGen)) {
        backBuffer.Reset();
        ReleaseSRWLockExclusive(&m_ringLock);
        return false;
    }

    if (m_sessionArmed && !m_zeroCopyAttempted) {
        std::string zcErr;
        if (!EnsureZeroCopyEncoderStartedLocked(static_cast<uint32_t>(bbDesc.Width), bbDesc.Height, bbDesc.Format, colorSpace, zcErr) && !zcErr.empty()) {
            AcquireSRWLockExclusive(&m_metaLock);
            m_zeroCopyFallbackReason = zcErr;
            ReleaseSRWLockExclusive(&m_metaLock);
        }
    }

    auto targetSlotBusyLocked = [&]() -> bool {
        const RingSlot& cur = m_slots[m_writeIdx];
        return (m_inFlightCount >= m_activeSlotCount) || cur.inFlight || cur.handedToEncoder;
    };

    if (targetSlotBusyLocked()) {
        // SAFE ComPtr Reset (`Safety #2` + `P1 #2`: `backBuffer` becomes nullptr IMMEDIATELY and we also wait if
        // `m_slots[m_writeIdx].handedToEncoder` is still held by async NVENC Lookahead while later slots were discarded!)
        backBuffer.Reset();
        if (!strictNoDrop) {
            m_ringSkips.fetch_add(1, std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&m_ringLock);
            return false;
        }

        // Bounded wait in strictNoDrop mode (covers cold ffmpeg.exe process spawn, P010->NV12 fallback & async Lookahead while aborting in <1ms on stop)!
        const uint64_t savedGen = m_sessionGen;
        const uint64_t ringWaitStartUs = QpcMicroseconds();
        const ULONGLONG waitBudgetMs = m_zeroCopyActive.load(std::memory_order_relaxed) ? 15000ULL : 20000ULL;
        const auto spaceDeadline = GetTickCount64() + waitBudgetMs;
        while (GetTickCount64() < spaceDeadline && m_sessionArmed && m_sessionGen == savedGen && targetSlotBusyLocked()) {
            if (m_sessionStopEvt && WaitForSingleObject(m_sessionStopEvt, 0) == WAIT_OBJECT_0) {
                break;
            }
            ReleaseSRWLockExclusive(&m_ringLock);
            if (m_sessionStopEvt) {
                HANDLE waits[2] = { m_slotFreeEvt, m_sessionStopEvt };
                if (WaitForMultipleObjects(2, waits, FALSE, 10) == WAIT_OBJECT_0 + 1) {
                    AcquireSRWLockExclusive(&m_ringLock);
                    break;
                }
            } else {
                WaitForSingleObject(m_slotFreeEvt, 10);
            }
            AcquireSRWLockExclusive(&m_ringLock);
        }
        {
            const uint64_t waitEndUs = QpcMicroseconds();
            const uint64_t waitedUs = (waitEndUs >= ringWaitStartUs) ? (waitEndUs - ringWaitStartUs) : 0;
            m_ringWaitSumUs.fetch_add(waitedUs, std::memory_order_relaxed);
            uint64_t prevMax = m_ringWaitMaxUs.load(std::memory_order_relaxed);
            while (waitedUs > prevMax && !m_ringWaitMaxUs.compare_exchange_weak(prevMax, waitedUs, std::memory_order_relaxed)) {}
        }

        const bool stoppedDuringWait = !m_sessionArmed || m_sessionGen != savedGen ||
                                       (m_sessionStopEvt && WaitForSingleObject(m_sessionStopEvt, 0) == WAIT_OBJECT_0);
        if (stoppedDuringWait) {
            if (errBuf && errCap) std::snprintf(errBuf, errCap, "session_stopping");
            ReleaseSRWLockExclusive(&m_ringLock);
            return false;
        }
        // Re-verify session, swapchain resize generation, current backbuffer index, and queue binding (`Safety #2`)!
        if (targetSlotBusyLocked()) {
            m_ringSkips.fetch_add(1, std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&m_ringLock);
            return false;
        }
        bool nowResizing = false;
        bool nowWarmup   = false;
        uint64_t nowScGen = 0;
        DXGI_COLOR_SPACE_TYPE nowCs = colorSpace;
        bbIdx = sc3->GetCurrentBackBufferIndex();
        ComPtr<ID3D12CommandQueue> recheckedQ;
        recheckedQ.Attach(ResolveQueueForSwapChain(swapChain, dev.Get(), bbIdx, nowResizing, nowWarmup, nowScGen, nowCs, nullptr, 0));
        if (nowResizing || nowScGen != scGen || recheckedQ.Get() != directQueue.Get() ||
            FAILED(swapChain->GetBuffer(bbIdx, __uuidof(ID3D12Resource), reinterpret_cast<void**>(backBuffer.GetAddressOf()))) || !backBuffer)
        {
            m_ringSkips.fetch_add(1, std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&m_ringLock);
            return false;
        }
        colorSpace = nowCs;
        bbDesc     = backBuffer->GetDesc();
        if (!checkStrictSourceSizeLocked(static_cast<uint32_t>(bbDesc.Width), bbDesc.Height, nowScGen)) {
            backBuffer.Reset();
            ReleaseSRWLockExclusive(&m_ringLock);
            return false;
        }
    }

    RingSlot& slot = m_slots[m_writeIdx];
    if (slot.quarantined && !RecreateSlotCommandObjectsLocked(slot)) {
        backBuffer.Reset();
        ReleaseSRWLockExclusive(&m_ringLock);
        return false;
    }

    const DWORD fenceWaitMs = strictNoDrop ? 100 : 0;
    if (slot.inFlight || slot.handedToEncoder ||
        !WaitFenceBoundedLocked(m_directFence, slot.directFenceVal, m_presentWaitEvt, fenceWaitMs) ||
        (slot.usedCopyQueue && !WaitFenceBoundedLocked(m_copyFence, slot.copyFenceVal, m_presentWaitEvt, fenceWaitMs)) ||
        (m_zeroCopyActive.load(std::memory_order_relaxed) && !WaitFenceBoundedLocked(m_zcReleaseFence, slot.zcReleaseTargetFv, m_presentWaitEvt, fenceWaitMs)))
    {
        backBuffer.Reset();
        m_ringSkips.fetch_add(1, std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&m_ringLock);
        return false;
    }

    const DXGI_FORMAT cleanSrcFmt = CleanDxgiFormat(bbDesc.Format);
    const simd::SourceColorKind srcColorKind = simd::ClassifySourceColor(bbDesc.Format, colorSpace);

    // =========================================================================
    // PATH A: IN-VRAM ZERO-COPY
    // =========================================================================
    if (m_zeroCopyActive.load(std::memory_order_relaxed)) {
        const bool colorMismatch = (srcColorKind == simd::SourceColorKind::Hdr10PqBt2020 && !m_zcIsHdr10Pq) ||
                                   (srcColorKind != simd::SourceColorKind::Hdr10PqBt2020 && m_zcIsHdr10Pq);
        const bool needCsNow = m_zeroCopyUsesCs ||
                               colorMismatch ||
                               (bbDesc.Width != m_zcWidth) ||
                               (bbDesc.Height != m_zcHeight) ||
                               (cleanSrcFmt != m_zcFormat);

        if (FAILED(slot.directAlloc->Reset()) || FAILED(slot.directList->Reset(slot.directAlloc, nullptr))) {
            backBuffer.Reset();
            ReleaseSRWLockExclusive(&m_ringLock);
            return false;
        }

        bool telemetryRecorded = false;
        if (needCsNow) {
            if (!m_compute.HasConvertPso() ||
                !EnsureLocalTextureLocked(m_srcScratchTex, m_srcScratchW, m_srcScratchH, m_srcScratchFmt,
                                          static_cast<uint32_t>(bbDesc.Width), bbDesc.Height, cleanSrcFmt,
                                          D3D12_RESOURCE_FLAG_NONE, m_nextDirectFv) ||
                !EnsureLocalTextureLocked(m_csUavOutTex, m_csUavOutW, m_csUavOutH, m_csUavOutFmt,
                                          m_zcWidth, m_zcHeight, m_zcFormat,
                                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, m_nextDirectFv))
            {
                slot.directList->Close();
                backBuffer.Reset();
                ReleaseSRWLockExclusive(&m_ringLock);
                return false;
            }

            D3D12_RESOURCE_BARRIER bStep1[2]{};
            bStep1[0].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            bStep1[0].Transition.pResource   = backBuffer.Get();
            bStep1[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            bStep1[0].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
            bStep1[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;

            bStep1[1]                        = bStep1[0];
            bStep1[1].Transition.pResource   = m_srcScratchTex;
            bStep1[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            bStep1[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
            slot.directList->ResourceBarrier(2, bStep1);

            D3D12_TEXTURE_COPY_LOCATION srcBb{ backBuffer.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
            D3D12_TEXTURE_COPY_LOCATION dstSc{ m_srcScratchTex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
            slot.directList->CopyTextureRegion(&dstSc, 0, 0, 0, &srcBb, nullptr);

            D3D12_RESOURCE_BARRIER bStep2[3]{};
            bStep2[0]                        = bStep1[0];
            bStep2[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            bStep2[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;

            bStep2[1]                        = bStep1[1];
            bStep2[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            bStep2[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

            bStep2[2]                        = bStep1[0];
            bStep2[2].Transition.pResource   = m_csUavOutTex;
            bStep2[2].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            bStep2[2].Transition.StateAfter  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            slot.directList->ResourceBarrier(3, bStep2);

            m_compute.RecordImageConvert(
                slot.directList, m_srcScratchTex, cleanSrcFmt, srcColorKind, m_zcIsHdr10Pq,
                static_cast<uint32_t>(bbDesc.Width), bbDesc.Height,
                m_csUavOutTex, m_zcFormat, m_zcWidth, m_zcHeight,
                m_sessOpts.hdrPaperWhiteNits, m_writeIdx);

            if (m_compute.HasTelemetryPso()) {
                telemetryRecorded = m_compute.RecordTelemetrySample64(
                    slot.directList, m_srcScratchTex, cleanSrcFmt, srcColorKind,
                    static_cast<uint32_t>(bbDesc.Width), bbDesc.Height,
                    m_sessOpts.hdrPaperWhiteNits, m_writeIdx);
            }

            D3D12_RESOURCE_BARRIER bStep3[2]{};
            bStep3[0]                        = bStep2[2];
            bStep3[0].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            bStep3[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;

            bStep3[1]                        = bStep1[0];
            bStep3[1].Transition.pResource   = slot.sharedTex;
            bStep3[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            bStep3[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
            slot.directList->ResourceBarrier(2, bStep3);

            slot.directList->CopyResource(slot.sharedTex, m_csUavOutTex);

            D3D12_RESOURCE_BARRIER bStep4[3]{};
            bStep4[0]                        = bStep2[1];
            bStep4[0].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            bStep4[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
            bStep4[1]                        = bStep3[0];
            bStep4[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            bStep4[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
            bStep4[2]                        = bStep3[1];
            bStep4[2].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            bStep4[2].Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
            slot.directList->ResourceBarrier(3, bStep4);
        } else {
            D3D12_RESOURCE_BARRIER bIn[2]{};
            bIn[0].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            bIn[0].Transition.pResource   = backBuffer.Get();
            bIn[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            bIn[0].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
            bIn[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;

            bIn[1]                        = bIn[0];
            bIn[1].Transition.pResource   = slot.sharedTex;
            bIn[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            bIn[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
            slot.directList->ResourceBarrier(2, bIn);

            slot.directList->CopyResource(slot.sharedTex, backBuffer.Get());

            if (m_compute.HasTelemetryPso()) {
                D3D12_RESOURCE_BARRIER bMid[2]{};
                bMid[0]                        = bIn[0];
                bMid[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                bMid[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
                bMid[1]                        = bIn[1];
                bMid[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                bMid[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                slot.directList->ResourceBarrier(2, bMid);

                // Pass ACTUAL `srcColorKind` (`Hdr10PqBt2020` when HDR10 passthrough!) instead of hardcoding SDR (`Correctness #2`)!
                telemetryRecorded = m_compute.RecordTelemetrySample64(
                    slot.directList, slot.sharedTex, m_zcFormat, srcColorKind,
                    m_zcWidth, m_zcHeight, m_sessOpts.hdrPaperWhiteNits, m_writeIdx);

                D3D12_RESOURCE_BARRIER bEnd = bMid[1];
                bEnd.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                bEnd.Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
                slot.directList->ResourceBarrier(1, &bEnd);
            } else {
                D3D12_RESOURCE_BARRIER bOut[2] = { bIn[0], bIn[1] };
                bOut[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                bOut[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
                bOut[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                bOut[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
                slot.directList->ResourceBarrier(2, bOut);
            }
        }

        if (FAILED(slot.directList->Close())) {
            backBuffer.Reset();
            ReleaseSRWLockExclusive(&m_ringLock);
            return false;
        }

        uint64_t dfv = 0;
        if (!SubmitBackbufferLocked(swapChain, dev.Get(), bbIdx, scGen, directQueue.Get(), slot, backBuffer.Get(), dfv, errBuf, errCap)) {
            backBuffer.Reset();
            ReleaseSRWLockExclusive(&m_ringLock);
            return false;
        }
        m_lastBbDirectFv = dfv;
        if (workerWakeEvt) m_directFence->SetEventOnCompletion(dfv, workerWakeEvt);
        backBuffer.Reset();

        slot.sessionGen        = m_sessionGen;
        slot.directFenceVal    = dfv;
        slot.readyFenceVal     = dfv;
        slot.usedCopyQueue     = false;
        slot.hasValidTelemetry = telemetryRecorded;
        slot.width             = m_zcWidth;
        slot.height            = m_zcHeight;
        slot.format            = m_zcFormat;
        slot.colorSpace        = m_zcIsHdr10Pq ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        slot.frameIndex        = frameIndex;
        slot.captureQpcUs      = captureQpcUs;
        slot.inFlight          = true;
        slot.handedToEncoder   = false;

        m_writeIdx = (m_writeIdx + 1) % m_activeSlotCount;
        ++m_inFlightCount;
        ReleaseSRWLockExclusive(&m_ringLock);
        outCopySubmitUs = QpcUs() - t0;
        return true;
    }

    // =========================================================================
    // PATH B: UNIVERSAL D3D12 READBACK WITH LOCKED SESSION CANVAS (`Safety #1`)
    // =========================================================================
    if (!m_readbackCanvasLocked) {
        uint32_t initW = static_cast<uint32_t>(bbDesc.Width) & ~1u;
        uint32_t initH = bbDesc.Height & ~1u;
        if (m_sessOpts.downscaleFactor == 2) {
            initW = (initW / 2) & ~1u;
            initH = (initH / 2) & ~1u;
        }
        if (m_sessOpts.lockedWidth >= 64 && m_sessOpts.lockedHeight >= 64) {
            initW = m_sessOpts.lockedWidth & ~1u;
            initH = m_sessOpts.lockedHeight & ~1u;
        }
        const bool allow10 = m_sessOpts.nvCfg.allow10Bit && (m_sessOpts.nvCfg.codec != "h264");
        const simd::ColorPipelinePlan cplan = simd::NegotiateColorPlan(bbDesc.Format, colorSpace, allow10, m_sessOpts.preserveHdr10Pq);

        const bool widthAlignedForSemi = cplan.output10Bit ? ((initW & 1u) == 0u) : ((initW & 3u) == 0u);
        if (m_sessOpts.preferGpuSemiPlanarReadback && m_compute.HasSemiPlanarPso() &&
            widthAlignedForSemi && initW >= 64 && initH >= 64)
        {
            // Keep exact requested positive-even canvas: 8-bit NV12 compute requires 4-pixel alignment,
            // so 2-pixel-only widths (e.g. 1366x768) fall through to exact raw readback + CPU pack.
            m_lockedReadbackW       = initW;
            m_lockedReadbackH       = initH & ~1u;
            m_readbackUseSemiPlanar = (m_lockedReadbackW >= 64 && m_lockedReadbackH >= 64);
            m_readbackSemiIs10Bit   = cplan.output10Bit;
            m_readbackHdr10Pq       = cplan.outputHdr10Pq;
        } else {
            m_lockedReadbackW       = std::max(2u, initW);
            m_lockedReadbackH       = std::max(2u, initH);
            m_readbackUseSemiPlanar = false;
            m_readbackSemiIs10Bit   = cplan.output10Bit;
            m_readbackHdr10Pq       = cplan.outputHdr10Pq;
        }
        m_readbackCanvasLocked = true;
    }

    if (m_readbackUseSemiPlanar) {
        const uint32_t outW = m_lockedReadbackW;
        const uint32_t outH = m_lockedReadbackH;
        const size_t semiBytes = m_readbackSemiIs10Bit
            ? (static_cast<size_t>(outW) * outH * 3)
            : ((static_cast<size_t>(outW) * outH * 3) / 2);

        if (EnsureLocalTextureLocked(m_srcScratchTex, m_srcScratchW, m_srcScratchH, m_srcScratchFmt,
                                     static_cast<uint32_t>(bbDesc.Width), bbDesc.Height, cleanSrcFmt,
                                     D3D12_RESOURCE_FLAG_NONE, m_nextDirectFv) &&
            EnsureSemiPlanarUavBufferLocked(slot, semiBytes))
        {
            if (!slot.readbackBuf || slot.bufCapacity < semiBytes) {
                if (CanAllocateReadbackBuffer(m_caps.adapterLuid, m_caps.isUmaArchitecture, semiBytes)) {
                    if (slot.readbackBuf) {
                        RetireResourceLocked(slot.readbackBuf, slot.usedCopyQueue ? m_copyFence : m_directFence, slot.readyFenceVal);
                        slot.readbackBuf = nullptr;
                        slot.bufCapacity = 0;
                    }
                    D3D12_HEAP_PROPERTIES rbHeap{ D3D12_HEAP_TYPE_READBACK };
                    D3D12_RESOURCE_DESC bufDesc{};
                    bufDesc.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
                    bufDesc.Width            = (semiBytes + 255ULL) & ~255ULL;
                    bufDesc.Height           = 1;
                    bufDesc.DepthOrArraySize = 1;
                    bufDesc.MipLevels        = 1;
                    bufDesc.SampleDesc.Count = 1;
                    bufDesc.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    m_device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &bufDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&slot.readbackBuf));
                    if (slot.readbackBuf) slot.bufCapacity = static_cast<size_t>(bufDesc.Width);
                }
            }

            if (slot.readbackBuf &&
                SUCCEEDED(slot.directAlloc->Reset()) &&
                SUCCEEDED(slot.directList->Reset(slot.directAlloc, nullptr)))
            {
                const bool offloadCopyQueue = (m_copyQueue != nullptr && slot.copyAlloc != nullptr && slot.copyList != nullptr);
                if (offloadCopyQueue && slot.copyFenceVal > 0 && !CheckFenceDoneLocked(m_copyFence, slot.copyFenceVal)) {
                    if (FAILED(directQueue->Wait(m_copyFence, slot.copyFenceVal))) {
                        slot.directList->Close();
                        backBuffer.Reset();
                        ReleaseSRWLockExclusive(&m_ringLock);
                        return false;
                    }
                }

                D3D12_RESOURCE_BARRIER b1[3]{};
                b1[0].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b1[0].Transition.pResource   = backBuffer.Get();
                b1[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b1[0].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                b1[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;

                b1[1]                        = b1[0];
                b1[1].Transition.pResource   = m_srcScratchTex;
                b1[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                b1[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;

                b1[2]                        = b1[0];
                b1[2].Transition.pResource   = slot.semiUavBuf;
                b1[2].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                b1[2].Transition.StateAfter  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                slot.directList->ResourceBarrier(3, b1);

                slot.directList->CopyResource(m_srcScratchTex, backBuffer.Get());

                D3D12_RESOURCE_BARRIER b2[2]{};
                b2[0]                        = b1[0];
                b2[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                b2[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
                b2[1]                        = b1[1];
                b2[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                b2[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                slot.directList->ResourceBarrier(2, b2);

                m_compute.RecordSemiPlanarConvert(
                    slot.directList, m_srcScratchTex, cleanSrcFmt, srcColorKind, m_readbackHdr10Pq,
                    static_cast<uint32_t>(bbDesc.Width), bbDesc.Height,
                    slot.semiUavBuf, outW, outH, m_readbackSemiIs10Bit,
                    m_sessOpts.hdrPaperWhiteNits, m_writeIdx);

                if (offloadCopyQueue) {
                    D3D12_RESOURCE_BARRIER b3[2]{};
                    b3[0]                        = b2[1];
                    b3[0].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                    b3[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
                    b3[1]                        = b1[2];
                    b3[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    b3[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
                    slot.directList->ResourceBarrier(2, b3);
                    if (FAILED(slot.directList->Close()) ||
                        FAILED(slot.copyAlloc->Reset()) ||
                        FAILED(slot.copyList->Reset(slot.copyAlloc, nullptr)))
                    {
                        backBuffer.Reset();
                        ReleaseSRWLockExclusive(&m_ringLock);
                        return false;
                    }
                    slot.copyList->CopyBufferRegion(slot.readbackBuf, 0, slot.semiUavBuf, 0, semiBytes);
                    if (FAILED(slot.copyList->Close())) {
                        backBuffer.Reset();
                        ReleaseSRWLockExclusive(&m_ringLock);
                        return false;
                    }

                    uint64_t dfv = 0;
                    if (!SubmitBackbufferLocked(swapChain, dev.Get(), bbIdx, scGen, directQueue.Get(), slot, backBuffer.Get(), dfv, errBuf, errCap)) {
                        backBuffer.Reset();
                        ReleaseSRWLockExclusive(&m_ringLock);
                        return false;
                    }
                    m_lastBbDirectFv = dfv;
                    backBuffer.Reset();

                    if (FAILED(m_copyQueue->Wait(m_directFence, dfv))) {
                        QuarantineBatchLocked(slot);
                        ReleaseSRWLockExclusive(&m_ringLock);
                        return false;
                    }
                    ID3D12CommandList* cLists[1] = { slot.copyList };
                    m_copyQueue->ExecuteCommandLists(1, cLists);
                    const uint64_t cfv = ++m_nextCopyFv;
                    if (FAILED(m_copyQueue->Signal(m_copyFence, cfv))) {
                        QuarantineBatchLocked(slot);
                        ReleaseSRWLockExclusive(&m_ringLock);
                        return false;
                    }
                    if (workerWakeEvt) m_copyFence->SetEventOnCompletion(cfv, workerWakeEvt);

                    slot.directFenceVal = dfv;
                    slot.copyFenceVal   = cfv;
                    slot.readyFenceVal  = cfv;
                    slot.usedCopyQueue  = true;
                    m_usedCopyQueueInSession.store(true, std::memory_order_relaxed);
                } else {
                    D3D12_RESOURCE_BARRIER bToCopy = b1[2];
                    bToCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    bToCopy.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
                    slot.directList->ResourceBarrier(1, &bToCopy);

                    slot.directList->CopyBufferRegion(slot.readbackBuf, 0, slot.semiUavBuf, 0, semiBytes);

                    D3D12_RESOURCE_BARRIER bEnd[2]{};
                    bEnd[0]                        = b2[1];
                    bEnd[0].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                    bEnd[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
                    bEnd[1]                        = bToCopy;
                    bEnd[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                    bEnd[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
                    slot.directList->ResourceBarrier(2, bEnd);
                    if (FAILED(slot.directList->Close())) {
                        backBuffer.Reset();
                        ReleaseSRWLockExclusive(&m_ringLock);
                        return false;
                    }

                    uint64_t dfv = 0;
                    if (!SubmitBackbufferLocked(swapChain, dev.Get(), bbIdx, scGen, directQueue.Get(), slot, backBuffer.Get(), dfv, errBuf, errCap)) {
                        backBuffer.Reset();
                        ReleaseSRWLockExclusive(&m_ringLock);
                        return false;
                    }
                    m_lastBbDirectFv = dfv;
                    if (workerWakeEvt) m_directFence->SetEventOnCompletion(dfv, workerWakeEvt);
                    backBuffer.Reset();

                    slot.directFenceVal = dfv;
                    slot.readyFenceVal  = dfv;
                    slot.usedCopyQueue  = false;
                }

                m_usedSemiPlanarInSession.store(true, std::memory_order_relaxed);
                slot.sessionGen        = m_sessionGen;
                slot.hasValidTelemetry = false;
                slot.width             = outW;
                slot.height            = outH;
                slot.rowPitch          = outW * (m_readbackSemiIs10Bit ? 2u : 1u);
                slot.format            = m_readbackSemiIs10Bit ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
                slot.colorSpace        = m_readbackHdr10Pq ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
                slot.frameIndex        = frameIndex;
                slot.captureQpcUs             = captureQpcUs;
                slot.inFlight          = true;
                slot.handedToEncoder   = false;

                m_writeIdx = (m_writeIdx + 1) % m_activeSlotCount;
                ++m_inFlightCount;
                ReleaseSRWLockExclusive(&m_ringLock);
                outCopySubmitUs = QpcUs() - t0;
                return true;
            }
        } else if (!m_usedSemiPlanarInSession.load(std::memory_order_relaxed)) {
            // Dedicated VRAM is saturated before the first semi-planar frame: latch onto zero-VRAM raw
            // system-RAM readback for the rest of this session to avoid repeated per-frame DXGI budget queries.
            m_readbackUseSemiPlanar = false;
            m_readbackVramZeroMode  = true;
        }
    }

    // Sub-path B2: Universal Raw Texture Readback (for systems where CS_ConvertSemiPlanar is disabled/unavailable
    // or dedicated VRAM is saturated). Uses `D3D12_HEAP_TYPE_READBACK` (system RAM on discrete GPUs).
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT   numRows    = 0;
    UINT64 rowBytes   = 0;
    UINT64 totalBytes = 0;
    dev->GetCopyableFootprints(&bbDesc, 0, 1, 0, &footprint, &numRows, &rowBytes, &totalBytes);

    if (!slot.readbackBuf || slot.bufCapacity < static_cast<size_t>(totalBytes)) {
        SystemMemorySnapshot memSnap{};
        if (!CanAllocateReadbackBuffer(m_caps.adapterLuid, m_caps.isUmaArchitecture, totalBytes, &memSnap)) {
            if (errBuf && errCap) {
                const unsigned long long reqMib = static_cast<unsigned long long>((totalBytes + (1024ULL * 1024ULL - 1ULL)) >> 20);
                if (m_caps.isUmaArchitecture || !memSnap.valid) {
                    std::snprintf(errBuf, errCap, "D3D12 readback buffer (%llu MiB) exceeds available %s budget",
                                  reqMib, m_caps.isUmaArchitecture ? "UMA VRAM" : "system commit");
                } else {
                    std::snprintf(errBuf, errCap,
                                  "D3D12 readback buffer (%llu MiB) exceeds available system commit budget (availPhys=%llu MiB, availCommit=%llu/%llu MiB)",
                                  reqMib,
                                  static_cast<unsigned long long>(memSnap.availPhysBytes >> 20),
                                  static_cast<unsigned long long>(memSnap.availCommitBytes >> 20),
                                  static_cast<unsigned long long>(memSnap.totalCommitBytes >> 20));
                }
            }
            backBuffer.Reset();
            ReleaseSRWLockExclusive(&m_ringLock);
            return false;
        }
        if (slot.readbackBuf) {
            RetireResourceLocked(slot.readbackBuf, slot.usedCopyQueue ? m_copyFence : m_directFence, slot.readyFenceVal);
            slot.readbackBuf = nullptr;
            slot.bufCapacity = 0;
        }
        D3D12_HEAP_PROPERTIES rbHeap{ D3D12_HEAP_TYPE_READBACK };
        D3D12_RESOURCE_DESC bufDesc{};
        bufDesc.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
        bufDesc.Width            = totalBytes;
        bufDesc.Height           = 1;
        bufDesc.DepthOrArraySize = 1;
        bufDesc.MipLevels        = 1;
        bufDesc.SampleDesc.Count = 1;
        bufDesc.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        const HRESULT rbHr = dev->CreateCommittedResource(
            &rbHeap, D3D12_HEAP_FLAG_NONE, &bufDesc, D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&slot.readbackBuf));
        if (FAILED(rbHr) || !slot.readbackBuf) {
            if (errBuf && errCap) {
                std::snprintf(errBuf, errCap, "D3D12 CreateCommittedResource(READBACK %llu MiB) failed (0x%08X)",
                              static_cast<unsigned long long>((totalBytes + (1024ULL * 1024ULL - 1ULL)) >> 20),
                              static_cast<unsigned>(rbHr));
            }
            backBuffer.Reset();
            ReleaseSRWLockExclusive(&m_ringLock);
            return false;
        }
        slot.bufCapacity = static_cast<size_t>(totalBytes);
    }

    bool useAsyncDmaQueue = false;
    if (!m_readbackVramZeroMode && m_copyQueue != nullptr && slot.copyAlloc != nullptr && slot.copyList != nullptr) {
        if (EnsureLocalTextureLocked(slot.localTex, slot.localW, slot.localH, slot.localFmt,
                                     static_cast<uint32_t>(bbDesc.Width), bbDesc.Height, bbDesc.Format,
                                     D3D12_RESOURCE_FLAG_NONE, slot.readyFenceVal))
        {
            useAsyncDmaQueue = true;
        } else {
            m_readbackVramZeroMode = true;
        }
    }

    if (FAILED(slot.directAlloc->Reset()) || FAILED(slot.directList->Reset(slot.directAlloc, nullptr))) {
        backBuffer.Reset();
        ReleaseSRWLockExclusive(&m_ringLock);
        return false;
    }

    if (useAsyncDmaQueue) {
        if (slot.copyFenceVal > 0 && !CheckFenceDoneLocked(m_copyFence, slot.copyFenceVal)) {
            if (FAILED(directQueue->Wait(m_copyFence, slot.copyFenceVal))) {
                slot.directList->Close();
                backBuffer.Reset();
                ReleaseSRWLockExclusive(&m_ringLock);
                return false;
            }
        }
        D3D12_RESOURCE_BARRIER bIn[2]{};
        bIn[0].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bIn[0].Transition.pResource   = backBuffer.Get();
        bIn[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        bIn[0].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        bIn[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        bIn[1]                        = bIn[0];
        bIn[1].Transition.pResource   = slot.localTex;
        bIn[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        bIn[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        slot.directList->ResourceBarrier(2, bIn);

        slot.directList->CopyResource(slot.localTex, backBuffer.Get());

        D3D12_RESOURCE_BARRIER bOut[2] = { bIn[0], bIn[1] };
        bOut[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        bOut[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
        bOut[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        bOut[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
        slot.directList->ResourceBarrier(2, bOut);

        if (FAILED(slot.directList->Close()) ||
            FAILED(slot.copyAlloc->Reset()) ||
            FAILED(slot.copyList->Reset(slot.copyAlloc, nullptr)))
        {
            backBuffer.Reset();
            ReleaseSRWLockExclusive(&m_ringLock);
            return false;
        }

        D3D12_TEXTURE_COPY_LOCATION srcLoc{ slot.localTex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource       = slot.readbackBuf;
        dstLoc.Type            = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstLoc.PlacedFootprint = footprint;
        slot.copyList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        if (FAILED(slot.copyList->Close())) {
            backBuffer.Reset();
            ReleaseSRWLockExclusive(&m_ringLock);
            return false;
        }

        uint64_t dfv = 0;
        if (!SubmitBackbufferLocked(swapChain, dev.Get(), bbIdx, scGen, directQueue.Get(), slot, backBuffer.Get(), dfv, errBuf, errCap)) {
            backBuffer.Reset();
            ReleaseSRWLockExclusive(&m_ringLock);
            return false;
        }
        m_lastBbDirectFv = dfv;
        backBuffer.Reset();

        if (FAILED(m_copyQueue->Wait(m_directFence, dfv))) {
            QuarantineBatchLocked(slot);
            ReleaseSRWLockExclusive(&m_ringLock);
            return false;
        }
        ID3D12CommandList* cLists[1] = { slot.copyList };
        m_copyQueue->ExecuteCommandLists(1, cLists);
        const uint64_t cfv = ++m_nextCopyFv;
        if (FAILED(m_copyQueue->Signal(m_copyFence, cfv))) {
            QuarantineBatchLocked(slot);
            ReleaseSRWLockExclusive(&m_ringLock);
            return false;
        }
        if (workerWakeEvt) m_copyFence->SetEventOnCompletion(cfv, workerWakeEvt);

        slot.directFenceVal = dfv;
        slot.copyFenceVal   = cfv;
        slot.readyFenceVal  = cfv;
        slot.usedCopyQueue  = true;
        m_usedCopyQueueInSession.store(true, std::memory_order_relaxed);
    } else {
        D3D12_RESOURCE_BARRIER toCopy{};
        toCopy.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy.Transition.pResource   = backBuffer.Get();
        toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        toCopy.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        slot.directList->ResourceBarrier(1, &toCopy);

        D3D12_TEXTURE_COPY_LOCATION srcLoc{ backBuffer.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource       = slot.readbackBuf;
        dstLoc.Type            = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstLoc.PlacedFootprint = footprint;
        slot.directList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

        D3D12_RESOURCE_BARRIER toPresent = toCopy;
        toPresent.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        toPresent.Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
        slot.directList->ResourceBarrier(1, &toPresent);
        if (FAILED(slot.directList->Close())) {
            backBuffer.Reset();
            ReleaseSRWLockExclusive(&m_ringLock);
            return false;
        }

        uint64_t dfv = 0;
        if (!SubmitBackbufferLocked(swapChain, dev.Get(), bbIdx, scGen, directQueue.Get(), slot, backBuffer.Get(), dfv, errBuf, errCap)) {
            backBuffer.Reset();
            ReleaseSRWLockExclusive(&m_ringLock);
            return false;
        }
        m_lastBbDirectFv = dfv;
        if (workerWakeEvt) m_directFence->SetEventOnCompletion(dfv, workerWakeEvt);
        backBuffer.Reset();

        slot.directFenceVal = dfv;
        slot.readyFenceVal  = dfv;
        slot.usedCopyQueue  = false;
    }

    slot.sessionGen        = m_sessionGen;
    slot.hasValidTelemetry = false;
    slot.width             = static_cast<uint32_t>(bbDesc.Width);
    slot.height            = bbDesc.Height;
    slot.rowPitch          = footprint.Footprint.RowPitch;
    slot.format            = bbDesc.Format;
    slot.colorSpace        = colorSpace;
    slot.frameIndex        = frameIndex;
    slot.captureQpcUs             = captureQpcUs;
    slot.inFlight          = true;
    slot.handedToEncoder   = false;

    m_writeIdx = (m_writeIdx + 1) % m_activeSlotCount;
    ++m_inFlightCount;
    ReleaseSRWLockExclusive(&m_ringLock);
    outCopySubmitUs = QpcUs() - t0;
    return true;
}

bool D3D12Backend::HarvestCompletedFrames(
    bool                         flushAll,
    const FrameReadyCallback&    readbackCb,
    const ZeroCopyFrameCallback& zeroCopyCb)
{

    while (true) {
        AcquireSRWLockExclusive(&m_ringLock);
        if (!m_directFence || m_inFlightCount == 0) {
            ReleaseSRWLockExclusive(&m_ringLock);
            break;
        }

        const uint32_t curReadIdx = m_readIdx;
        RingSlot& slot = m_slots[curReadIdx];
        if (!slot.inFlight || slot.handedToEncoder) {
            ReleaseSRWLockExclusive(&m_ringLock);
            break;
        }

        const bool isZc = m_zeroCopyActive.load(std::memory_order_relaxed);
        ID3D12Fence* checkFence = (!isZc && slot.usedCopyQueue) ? m_copyFence : m_directFence;
        const uint64_t expectedGen = slot.sessionGen;
        const uint64_t waitFv      = slot.readyFenceVal;

        uint64_t completed = checkFence->GetCompletedValue();
        if (completed == UINT64_MAX) {
            m_harvestFailed = true;
            HRESULT r = m_device ? m_device->GetDeviceRemovedReason() : DXGI_ERROR_DEVICE_REMOVED;
            const HRESULT effR = FAILED(r) ? r : DXGI_ERROR_DEVICE_REMOVED;
            m_deviceRemovedHr.store(effR, std::memory_order_relaxed);
            if (m_lastHarvestError.empty()) {
                char ebuf[96]{};
                std::snprintf(ebuf, sizeof(ebuf), "D3D12 GPU fence device removed (0x%08X)", static_cast<unsigned>(effR));
                m_lastHarvestError = ebuf;
            }
            slot.inFlight = false;
            m_readIdx = (m_readIdx + 1) % m_activeSlotCount;
            if (m_inFlightCount > 0) --m_inFlightCount;
            ReleaseSRWLockExclusive(&m_ringLock);
            break;
        }

        if (completed < waitFv) {
            if (!flushAll && m_inFlightCount < m_activeSlotCount - 1) {
                ReleaseSRWLockExclusive(&m_ringLock);
                break;
            }
            // `UC-4`: `m_workerWaitEvt` is a shared auto-reset event that may still hold a stale signal from an
            // earlier timed-out wait whose fence completed later. Reset it BEFORE `SetEventOnCompletion` and loop
            // up to the bounded drain deadline so `flushAll` NEVER exits in `0 ms` leaving the final frame unharvested!
            const ULONGLONG waitBudgetMs = flushAll ? 5000ULL : 25ULL;
            const ULONGLONG waitDeadline = GetTickCount64() + waitBudgetMs;
            uint64_t recheck = completed;
            while (recheck < waitFv) {
                const ULONGLONG nowTick = GetTickCount64();
                if (nowTick >= waitDeadline) break;
                const DWORD remMs = static_cast<DWORD>(waitDeadline - nowTick);
                if (m_workerWaitEvt) ResetEvent(m_workerWaitEvt);
                checkFence->SetEventOnCompletion(waitFv, m_workerWaitEvt);
                recheck = checkFence->GetCompletedValue();
                if (recheck >= waitFv) break;
                ReleaseSRWLockExclusive(&m_ringLock);
                WaitForSingleObject(m_workerWaitEvt, remMs);
                AcquireSRWLockExclusive(&m_ringLock);
                recheck = checkFence->GetCompletedValue();
                if (recheck == UINT64_MAX) {
                    m_harvestFailed = true;
                    HRESULT r = m_device ? m_device->GetDeviceRemovedReason() : DXGI_ERROR_DEVICE_REMOVED;
                    const HRESULT effR = FAILED(r) ? r : DXGI_ERROR_DEVICE_REMOVED;
                    m_deviceRemovedHr.store(effR, std::memory_order_relaxed);
                    if (m_lastHarvestError.empty()) {
                        char ebuf[96]{};
                        std::snprintf(ebuf, sizeof(ebuf), "D3D12 GPU fence wait device removed (0x%08X)", static_cast<unsigned>(effR));
                        m_lastHarvestError = ebuf;
                    }
                    break;
                }
                if (!m_slots[curReadIdx].inFlight ||
                    m_slots[curReadIdx].handedToEncoder ||
                    m_slots[curReadIdx].sessionGen != expectedGen ||
                    !flushAll)
                {
                    break;
                }
            }
            if (!m_slots[curReadIdx].inFlight ||
                m_slots[curReadIdx].handedToEncoder ||
                m_slots[curReadIdx].sessionGen != expectedGen ||
                recheck == UINT64_MAX ||
                recheck < waitFv)
            {
                ReleaseSRWLockExclusive(&m_ringLock);
                break;
            }
        }

        if (isZc) {
            ZeroCopyReadyFrame zf{};
            zf.vramSlot   = curReadIdx;
            zf.gpuReadyFv = slot.readyFenceVal;
            zf.releaseFv  = slot.zcReleaseTargetFv;
            zf.sessionGen = slot.sessionGen;
            zf.frameIndex = slot.frameIndex;
            zf.captureQpcUs      = slot.captureQpcUs;
            if (slot.hasValidTelemetry && m_compute.HasTelemetryPso()) {
                // Return the raw 8x8 luma grid without advancing m_zcPrevGrid here; CaptureManager
                // advances its single motion baseline strictly after verdict commit and skip_initial_frames.
                m_compute.ReadTelemetrySlot(curReadIdx, nullptr, false, zf.telemetry);
            }
            slot.handedToEncoder = true;
            m_readIdx = (m_readIdx + 1) % m_activeSlotCount;
            ReleaseSRWLockExclusive(&m_ringLock);

            if (zeroCopyCb) zeroCopyCb(zf);
            else DiscardZeroCopySlot(zf);
            continue;
        }

        ID3D12Resource* rb     = m_slots[curReadIdx].readbackBuf;
        const size_t    rbCap  = m_slots[curReadIdx].bufCapacity;
        if (!rb) {
            m_harvestFailed = true;
            if (m_lastHarvestError.empty()) m_lastHarvestError = "D3D12 readback buffer missing during harvest";
            m_slots[curReadIdx].inFlight = false;
            m_readIdx = (m_readIdx + 1) % m_activeSlotCount;
            if (m_inFlightCount > 0) --m_inFlightCount;
            ReleaseSRWLockExclusive(&m_ringLock);
            continue;
        }
        rb->AddRef();

        RuntimeGpuCapabilities caps = GetCapabilities();
        MappedReadbackFrame frame{};
        frame.dataCapacity  = rbCap;
        frame.width         = m_slots[curReadIdx].width;
        frame.height        = m_slots[curReadIdx].height;
        frame.rowPitch      = m_slots[curReadIdx].rowPitch;
        frame.format        = m_slots[curReadIdx].format;
        frame.colorSpace    = m_slots[curReadIdx].colorSpace;
        frame.frameIndex    = m_slots[curReadIdx].frameIndex;
        frame.captureQpcUs         = m_slots[curReadIdx].captureQpcUs;
        frame.vendorId      = caps.vendorId;
        frame.adapterLuid   = caps.adapterLuid;
        frame.usedCopyQueue = m_slots[curReadIdx].usedCopyQueue;
        std::snprintf(frame.gpuName, sizeof(frame.gpuName), "%s", caps.adapterName.c_str());

        size_t mapBytes = static_cast<size_t>(frame.rowPitch) * frame.height;
        if (frame.format == DXGI_FORMAT_NV12)      mapBytes = (static_cast<size_t>(frame.width) * frame.height * 3) / 2;
        else if (frame.format == DXGI_FORMAT_P010) mapBytes = static_cast<size_t>(frame.width) * frame.height * 3;
        mapBytes = std::min(mapBytes, rbCap);
        ReleaseSRWLockExclusive(&m_ringLock);

        D3D12_RANGE readRange{ 0, mapBytes };
        void* mappedPtr = nullptr;
        const HRESULT mapHr = (mapBytes > 0) ? rb->Map(0, &readRange, &mappedPtr) : E_INVALIDARG;
        const bool mapped = (mapBytes > 0) && SUCCEEDED(mapHr) && mappedPtr;
        if (mapped) {
            frame.data = static_cast<const uint8_t*>(mappedPtr);
            if (readbackCb) readbackCb(frame);
            D3D12_RANGE emptyWrite{ 0, 0 };
            rb->Unmap(0, &emptyWrite);
        }
        rb->Release();

        AcquireSRWLockExclusive(&m_ringLock);
        if (!mapped) {
            m_harvestFailed = true;
            if (m_lastHarvestError.empty()) {
                char ebuf[96]{};
                std::snprintf(ebuf, sizeof(ebuf), "D3D12 readback buffer Map failed (0x%08X)", static_cast<unsigned>(mapHr));
                m_lastHarvestError = ebuf;
            }
        }
        if (m_slots[curReadIdx].sessionGen == expectedGen) {
            m_slots[curReadIdx].inFlight = false;
            m_readIdx = (m_readIdx + 1) % m_activeSlotCount;
            if (m_inFlightCount > 0) --m_inFlightCount;
        }
        ReleaseSRWLockExclusive(&m_ringLock);
        if (m_slotFreeEvt) SetEvent(m_slotFreeEvt);

    }

    AcquireSRWLockShared(&m_ringLock);
    bool clean = !m_harvestFailed;
    if (flushAll) {
        for (const auto& slot : m_slots) if (slot.inFlight && !slot.handedToEncoder) clean = false;
    }
    ReleaseSRWLockShared(&m_ringLock);
    return clean;
}

bool D3D12Backend::EncodeAndReleaseZeroCopySlot(const ZeroCopyReadyFrame& zf, int64_t mediaPtsUs, std::string& outErr) {
    AcquireSRWLockExclusive(&m_ringLock);
    const uint64_t releaseFv = ++m_nextReleaseFv;
    ReleaseSRWLockExclusive(&m_ringLock);

    bool acceptedByEncoder = false;
    bool ok = m_nvZeroCopy.EncodeVramSlot(
        zf.vramSlot,
        zf.gpuReadyFv,
        releaseFv,
        zf.frameIndex,
        mediaPtsUs,
        acceptedByEncoder,
        outErr);

    // Closed Bidirectional Fence Contract (`Safety #4` + `P1 #2`):
    // ONLY discard/recycle `zf` if NVENC did NOT accept it (`!acceptedByEncoder`), and NEVER signal `m_zcReleaseFence`
    // out of order on the CPU (which could advance the monotonic fence past an earlier still-encoding slot)!
    if (!ok && !acceptedByEncoder) {
        AcquireSRWLockExclusive(&m_ringLock);
        if (m_nextReleaseFv == releaseFv) --m_nextReleaseFv;
        ReleaseSRWLockExclusive(&m_ringLock);
        DiscardZeroCopySlot(zf);
    }
    return ok;
}

void D3D12Backend::DiscardZeroCopySlot(const ZeroCopyReadyFrame& zf) {
    CompleteSlotByIndex(zf.vramSlot, zf.sessionGen, 0, false);
}

bool D3D12Backend::OnBeforeResizeBuffers(IDXGISwapChain* rawSwapChain) {
    ComPtr<IDXGISwapChain> swapChain = UnwrapSwapChain(rawSwapChain);
    ComPtr<ID3D12Device> device = UnwrapSwapChainD3D12Device(swapChain.Get());
    if (!swapChain || !device) return true;
    AcquireSRWLockExclusive(&m_mapLock);
    auto* entry = FindOrCreateEntryLocked(swapChain.Get(), CanonicalIdentity(device.Get()));
    if (entry) {
        if (entry->resizeDepth == 0) {
            entry->preResizeBufferCount = entry->bufferCount;
            entry->generation = ++m_swapGeneration;
        }
        ++entry->resizeDepth;
    }
    ReleaseSRWLockExclusive(&m_mapLock);
    if (!entry) return false;

    // Acquire exclusive `m_ringLock` (proving zero active `GetBuffer` ComPtrs exist in `EnqueuePresentCopy`),
    // and wait up to 3000 ms for `m_lastBbDirectFv` (the exact DirectQueue fence where `backBuffer` returned to `PRESENT`)!
    AcquireSRWLockExclusive(&m_ringLock);
    const bool ready = WaitForBackbufferLocked(3000);
    ScavengeRetiredObjectsLocked();
    ReleaseSRWLockExclusive(&m_ringLock);
    return ready;
}

void D3D12Backend::OnAfterResizeBuffers(IDXGISwapChain* rawSwapChain, HRESULT resizeHr, bool newQueueMap) {
    ComPtr<IDXGISwapChain> swapChain = UnwrapSwapChain(rawSwapChain);
    if (!swapChain) return;
    DXGI_SWAP_CHAIN_DESC desc{};
    const bool hasDesc = SUCCEEDED(resizeHr) && SUCCEEDED(swapChain->GetDesc(&desc));
    IUnknown* scId = CanonicalIdentity(swapChain.Get());
    const bool disableWitness = m_disableDxgiWitness.load(std::memory_order_acquire);
    bool hasEff = false;
    QueueProofKind effKind = QueueProofKind::Unproven;
    AcquireSRWLockExclusive(&m_mapLock);
    for (int i = 0; i < 16; ++i) {
        if (m_scMap[i].scIdentity == scId) {
            const bool hadResizeLatch = (m_scMap[i].resizeDepth > 0);
            if (m_scMap[i].resizeDepth > 0) --m_scMap[i].resizeDepth;
            if (SUCCEEDED(resizeHr)) {
                auto& entry = m_scMap[i];
                const UINT oldBufCount = hadResizeLatch ? entry.preResizeBufferCount : entry.bufferCount;
                if (entry.resizeDepth == 0) entry.preResizeBufferCount = 0;
                const uint32_t oldFullMask = (oldBufCount > 0 && oldBufCount <= kMaxSwapBuffers)
                    ? ((oldBufCount >= 32u) ? 0xFFFFFFFFu : ((1u << oldBufCount) - 1u))
                    : 0u;
                const bool hadFullPriorWitness = (oldFullMask != 0u) && !entry.witnessConflict &&
                                                 ((entry.witnessedMask & oldFullMask) == oldFullMask);

                entry.generation = ++m_swapGeneration;
                if (!entry.colorSpaceExplicit) entry.colorSpaceProbed = false;
                if (hasDesc && desc.BufferCount > 0 && entry.proofKind != QueueProofKind::ResizeBuffers1) {
                    entry.bufferCount = std::min<UINT>(desc.BufferCount, kMaxSwapBuffers);
                }
                if (!newQueueMap && !entry.resizeDepth) {
                    if (entry.proofKind == QueueProofKind::ResizeBuffers1) {
                        for (auto*& wq : entry.witnessedQueues) {
                            if (wq) { wq->Release(); wq = nullptr; }
                        }
                        entry.witnessedMask       = 0;
                        entry.unwitnessedPresents = 0;
                        entry.witnessConflict     = false;
                        for (auto*& bq : entry.bufferQueues) {
                            if (bq) { bq->Release(); bq = nullptr; }
                        }
                        if (hasDesc && desc.BufferCount > 0) {
                            entry.bufferCount = std::min<UINT>(desc.BufferCount, kMaxSwapBuffers);
                        }
                        entry.proofKind       = QueueProofKind::Unproven;
                        entry.queueProven     = false;
                        entry.cadenceKind     = QueueProofKind::Unproven;
                        entry.candidateQueue  = nullptr;
                        entry.candidateStreak = 0;
                        entry.windowSeq       = m_seenSeq;
                    } else if (hadFullPriorWitness) {
                        // `UC-5`: Plain `IDXGISwapChain::ResizeBuffers` CANNOT change a D3D12 swapchain's present queue,
                        // and ONLY when ALL prior buffers (`0 .. oldBufCount - 1`) were already witnessed to a single
                        // uniform queue is it proven that no pre-attach per-buffer `ResizeBuffers1` split exists!
                        ID3D12CommandQueue* singleQ   = nullptr;
                        IUnknown*           singleId  = nullptr;
                        bool                uniform   = true;
                        for (UINT b = 0; b < oldBufCount; ++b) {
                            if (!entry.witnessedQueues[b]) { uniform = false; break; }
                            IUnknown* qId = CanonicalIdentity(entry.witnessedQueues[b]);
                            if (!singleQ) {
                                singleQ  = entry.witnessedQueues[b];
                                singleId = qId;
                            } else if (qId != singleId) {
                                uniform = false;
                                break;
                            }
                        }
                        if (uniform && singleQ) {
                            singleQ->AddRef();
                            for (auto*& wq : entry.witnessedQueues) {
                                if (wq) { wq->Release(); wq = nullptr; }
                            }
                            const UINT cnt = std::clamp<UINT>(entry.bufferCount, 1u, kMaxSwapBuffers);
                            for (UINT b = 0; b < cnt; ++b) {
                                singleQ->AddRef();
                                entry.witnessedQueues[b] = singleQ;
                            }
                            singleQ->Release();
                            entry.witnessedMask       = (cnt >= 32u) ? 0xFFFFFFFFu : ((1u << cnt) - 1u);
                            entry.unwitnessedPresents = 0;
                        } else {
                            for (auto*& wq : entry.witnessedQueues) {
                                if (wq) { wq->Release(); wq = nullptr; }
                            }
                            entry.witnessedMask       = 0;
                            entry.unwitnessedPresents = 0;
                            entry.witnessConflict     = false;
                        }
                    } else {
                        for (auto*& wq : entry.witnessedQueues) {
                            if (wq) { wq->Release(); wq = nullptr; }
                        }
                        entry.witnessedMask       = 0;
                        entry.unwitnessedPresents = 0;
                        entry.witnessConflict     = false;
                    }
                }
            }
            effKind = EffectiveProofKindLocked(m_scMap[i], disableWitness);
            hasEff  = true;
            break;
        }
    }
    ReleaseSRWLockExclusive(&m_mapLock);
    if (hasEff) SyncLastQueueProofMode(effKind);
}

void D3D12Backend::ReleaseSlotPayloadsLocked(bool keepCommandObjects) {
    // Fence-Verified Safe Retirement (`Safety #3`):
    // NEVER call `->Release()` directly on any resource whose GPU / NVENC fence has not yet completed;
    // any still-in-flight resource is deferred into `m_retired` with a refcounted fence pointer!
    for (uint32_t i = 0; i < kMaxSlots; ++i) {
        RingSlot& s = m_slots[i];
        if (s.quarantined) {
            QuarantineSlotLocked(s);
            continue;
        }

        ID3D12Fence* readbackFence = s.usedCopyQueue ? m_copyFence : m_directFence;
        const uint64_t rbFv        = s.usedCopyQueue ? s.copyFenceVal : s.directFenceVal;

        if (!keepCommandObjects) {
            if (s.directList)  { RetireResourceLocked(s.directList,  m_directFence, s.directFenceVal); s.directList  = nullptr; }
            if (s.directAlloc) { RetireResourceLocked(s.directAlloc, m_directFence, s.directFenceVal); s.directAlloc = nullptr; }
            if (s.copyList)    { RetireResourceLocked(s.copyList,    m_copyFence,   s.copyFenceVal);   s.copyList    = nullptr; }
            if (s.copyAlloc)   { RetireResourceLocked(s.copyAlloc,   m_copyFence,   s.copyFenceVal);   s.copyAlloc   = nullptr; }
        }

        if (s.sharedTex) {
            // Shared texture requires BOTH DirectQueue write (`s.directFenceVal`) AND NVENC release (`s.zcReleaseTargetFv`)!
            if (CheckFenceDoneLocked(m_directFence, s.directFenceVal)) {
                RetireResourceLocked(s.sharedTex, m_zcReleaseFence, s.zcReleaseTargetFv);
            } else {
                RetireResourceLocked(s.sharedTex, m_directFence, s.directFenceVal);
            }
            s.sharedTex = nullptr;
        }
        if (s.localTex)    { RetireResourceLocked(s.localTex,    readbackFence, rbFv); s.localTex    = nullptr; }
        if (s.semiUavBuf)  { RetireResourceLocked(s.semiUavBuf,  readbackFence, rbFv); s.semiUavBuf  = nullptr; }
        if (s.readbackBuf) { RetireResourceLocked(s.readbackBuf, readbackFence, rbFv); s.readbackBuf = nullptr; }

        if (!keepCommandObjects) {
            s.directFenceVal = s.copyFenceVal = s.readyFenceVal = s.zcReleaseTargetFv = 0;
            s.usedCopyQueue = false;
        }
        s.sharedW = s.sharedH = s.localW = s.localH = 0;
        s.semiUavCap  = 0;
        s.bufCapacity = 0;
        s.inFlight    = false;
        s.handedToEncoder = false;
    }

    if (m_srcScratchTex) { RetireResourceLocked(m_srcScratchTex, m_directFence, m_nextDirectFv); m_srcScratchTex = nullptr; m_srcScratchW = m_srcScratchH = 0; }
    if (m_csUavOutTex)   { RetireResourceLocked(m_csUavOutTex,   m_directFence, m_nextDirectFv); m_csUavOutTex   = nullptr; m_csUavOutW   = m_csUavOutH   = 0; }
    m_compute.InvalidateDescriptorCache();
}

void D3D12Backend::ReleaseDeviceResourcesLocked(bool processShuttingDown) {
    m_nvZeroCopy.Stop(processShuttingDown ? 3000 : 5000);

    const bool directIdle = WaitFenceBoundedLocked(m_directFence,    m_nextDirectFv,  m_retireWaitEvt, 2000);
    WaitFenceBoundedLocked(m_copyFence,      m_nextCopyFv,    m_retireWaitEvt, 2000);
    WaitFenceBoundedLocked(m_zcReleaseFence, m_nextReleaseFv, m_retireWaitEvt, 2000);

    ReleaseSlotPayloadsLocked(false);
    ScavengeRetiredObjectsLocked();

    // Only destroy `m_compute` heaps/PSOs when `directIdle` is proven (`Safety #3`)!
    if (directIdle) m_compute.Shutdown();
    else m_compute.Quarantine(IsolationObjectsLocked());

    if (m_boundQueue)     { m_boundQueue->Release();     m_boundQueue     = nullptr; }
    if (m_copyQueue)      { m_copyQueue->Release();      m_copyQueue      = nullptr; }
    if (m_zcReleaseFence) { m_zcReleaseFence->Release(); m_zcReleaseFence = nullptr; }
    if (m_copyFence)      { m_copyFence->Release();      m_copyFence      = nullptr; }
    if (m_directFence)    { m_directFence->Release();    m_directFence    = nullptr; }
    if (m_device)         { m_device->Release();         m_device         = nullptr; }
    m_devIdent = nullptr;
    m_nextDirectFv = m_nextCopyFv = m_nextReleaseFv = m_lastBbDirectFv = 0;
    m_unknownBackbufferCompletion = false;

    m_zeroCopyActive.store(false, std::memory_order_release);
    m_zeroCopyAttempted    = false;
    m_zeroCopyUsesCs       = false;
    m_zcIsHdr10Pq          = false;
    m_readbackCanvasLocked = false;
    m_readbackVramZeroMode = false;
    m_inFlightCount = m_writeIdx = m_readIdx = 0;
}

void D3D12Backend::Shutdown() {
    m_nvZeroCopy.Stop(3000);

    AcquireSRWLockExclusive(&m_ringLock);
    m_sessionArmed = false;
    ReleaseDeviceResourcesLocked(true);
    ReleaseSRWLockExclusive(&m_ringLock);

    AcquireSRWLockExclusive(&m_mapLock);
    for (int i = 0; i < 16; ++i) {
        if (m_scMap[i].defaultQueue) { m_scMap[i].defaultQueue->Release(); m_scMap[i].defaultQueue = nullptr; }
        for (UINT b = 0; b < kMaxSwapBuffers; ++b) {
            if (m_scMap[i].bufferQueues[b]) { m_scMap[i].bufferQueues[b]->Release(); m_scMap[i].bufferQueues[b] = nullptr; }
            if (m_scMap[i].witnessedQueues[b]) { m_scMap[i].witnessedQueues[b]->Release(); m_scMap[i].witnessedQueues[b] = nullptr; }
        }
        m_scMap[i].scIdentity = nullptr;
    }
    for (auto& q : m_seenQueues) if (q.queue) q.queue->Release();
    m_seenQueues.clear();
    ReleaseSRWLockExclusive(&m_mapLock);
}

} // namespace uecap
