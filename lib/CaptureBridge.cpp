#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <mmdeviceapi.h>
#include <propsys.h>
#include <functiondiscoverykeys_devpkey.h>
#pragma comment(lib, "propsys.lib")

#include <objbase.h>
#include <oleauto.h>
#include <dshow.h>
#include <dvdmedia.h>
#include <strmif.h>
#include <uuids.h>

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <d3d11.h>
#include <dxgi1_2.h>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

#ifndef CAPTUREBRIDGE_EXPORTS
#define CAPTUREBRIDGE_EXPORTS
#endif
#include "CaptureBridge.h"

#include <cfgmgr32.h>
#if defined(_MSC_VER)
#pragma comment(lib, "cfgmgr32.lib")
#endif

#include <wincodec.h>
#pragma comment(lib, "windowscodecs.lib")

#if defined(_M_X64) || defined(_M_AMD64)
#include <intrin.h>
#endif

using Microsoft::WRL::ComPtr;

namespace {

template <typename T>
void SafeRelease(T*& p)
{
    if (p)
    {
        p->Release();
        p = nullptr;
    }
}

static constexpr UINT32 kDefaultAudioSampleRate = 44100;
static constexpr UINT32 kDefaultAudioChannels   = 2;
static constexpr UINT32 kDefaultAudioBits       = 16;
static constexpr UINT32 kAudioBitrateBps        = 192000; // 192 kbps
static constexpr UINT32 kAudioAvgBytesPerSec   = kAudioBitrateBps / 8;

static uint32_t ComputeH264BitrateBps(int32_t width, int32_t height, double effFps, int32_t fixedQuality)
{
    const int qClamped = std::clamp(fixedQuality, 0, 100);
    const double bppFactor = 0.04 + (static_cast<double>(qClamped) / 100.0) * 0.31;
    const double rawBps = static_cast<double>(width) * static_cast<double>(height) * effFps * bppFactor;
    return static_cast<uint32_t>(std::clamp(rawBps, 500e3, 150e6));
}

static inline uint8_t ClampRangeU8(int v, int lo, int hi) noexcept
{
    if (v < lo) return static_cast<uint8_t>(lo);
    if (v > hi) return static_cast<uint8_t>(hi);
    return static_cast<uint8_t>(v);
}

static void ConvertBgraToNv12Range(
    const uint8_t* bgra,
    int width,
    int height,
    uint8_t* nv12Dst,
    size_t yStart,
    size_t yEnd) noexcept
{
    const size_t w = static_cast<size_t>(width);
    const size_t h = static_cast<size_t>(height);
    if (w == 0 || h == 0 || yStart >= yEnd || yStart >= h) return;
    const size_t clampedEnd = std::min(yEnd, h);
    const size_t srcStride = w * 4;
    const size_t yPlaneSize = w * h;

    uint8_t* yPlane = nv12Dst;
    uint8_t* uvPlane = nv12Dst + yPlaneSize;

#if defined(_M_X64) || defined(_M_AMD64)
    if (width >= 16 && (width % 2) == 0 && (yStart % 2) == 0)
    {
        const __m128i zero = _mm_setzero_si128();
        const __m128i maskBr = _mm_set1_epi32(0x00FF00FF);
        const __m128i maskG  = _mm_set1_epi32(0x000000FF);
        const __m128i yCoeffBr = _mm_set1_epi32(static_cast<int>(0x00420019u));
        const __m128i yCoeffG  = _mm_set1_epi16(129);
        const __m128i yBias32  = _mm_set1_epi32(128 + (16 << 8));
        const __m128i yMin8    = _mm_set1_epi8(16);
        const __m128i yMax8    = _mm_set1_epi8(static_cast<char>(235));

        auto computeYRow = [&](const uint8_t* srcRow, uint8_t* dstY) {
            size_t x = 0;
            for (; x + 7 < w; x += 8)
            {
                const __m128i p0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(srcRow + x * 4));
                const __m128i p1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(srcRow + x * 4 + 16));

                const __m128i br0 = _mm_and_si128(p0, maskBr);
                const __m128i br1 = _mm_and_si128(p1, maskBr);
                const __m128i g0  = _mm_and_si128(_mm_srli_epi32(p0, 8), maskG);
                const __m128i g1  = _mm_and_si128(_mm_srli_epi32(p1, 8), maskG);

                const __m128i yBr0 = _mm_add_epi32(_mm_madd_epi16(br0, yCoeffBr), yBias32);
                const __m128i yBr1 = _mm_add_epi32(_mm_madd_epi16(br1, yCoeffBr), yBias32);

                const __m128i yG0_16 = _mm_mullo_epi16(_mm_packs_epi32(g0, zero), yCoeffG);
                const __m128i yG1_16 = _mm_mullo_epi16(_mm_packs_epi32(g1, zero), yCoeffG);
                const __m128i yG0_32 = _mm_unpacklo_epi16(yG0_16, zero);
                const __m128i yG1_32 = _mm_unpacklo_epi16(yG1_16, zero);

                const __m128i y0 = _mm_srli_epi32(_mm_add_epi32(yBr0, yG0_32), 8);
                const __m128i y1 = _mm_srli_epi32(_mm_add_epi32(yBr1, yG1_32), 8);

                __m128i y8 = _mm_packus_epi16(_mm_packs_epi32(y0, y1), zero);
                y8 = _mm_max_epu8(y8, yMin8);
                y8 = _mm_min_epu8(y8, yMax8);
                _mm_storel_epi64(reinterpret_cast<__m128i*>(dstY + x), y8);
            }

            for (; x < w; ++x)
            {
                const size_t px = x * 4;
                const int b = srcRow[px + 0], g = srcRow[px + 1], r = srcRow[px + 2];
                dstY[x] = ClampRangeU8(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16, 16, 235);
            }
        };

        for (size_t y = yStart; y < clampedEnd; y += 2)
        {
            const uint8_t* row0 = bgra + y * srcStride;
            const uint8_t* row1 = (y + 1 < h) ? (row0 + srcStride) : row0;

            uint8_t* yRow0 = yPlane + y * w;
            uint8_t* uvRow = uvPlane + (y / 2) * w;

            computeYRow(row0, yRow0);
            if (y + 1 < clampedEnd)
            {
                uint8_t* yRow1 = yPlane + (y + 1) * w;
                computeYRow(row1, yRow1);
            }

            for (size_t x = 0; x + 1 < w; x += 2)
            {
                const size_t px0 = x * 4, px1 = (x + 1) * 4;
                const int rAvg = (row0[px0 + 2] + row0[px1 + 2] + row1[px0 + 2] + row1[px1 + 2] + 2) >> 2;
                const int gAvg = (row0[px0 + 1] + row0[px1 + 1] + row1[px0 + 1] + row1[px1 + 1] + 2) >> 2;
                const int bAvg = (row0[px0 + 0] + row0[px1 + 0] + row1[px0 + 0] + row1[px1 + 0] + 2) >> 2;

                uvRow[x + 0] = ClampRangeU8(((-38 * rAvg - 74 * gAvg + 112 * bAvg + 128) >> 8) + 128, 16, 240);
                uvRow[x + 1] = ClampRangeU8(((112 * rAvg - 94 * gAvg - 18 * bAvg + 128) >> 8) + 128, 16, 240);
            }
        }
        return;
    }
#endif

    for (size_t y = yStart; y < clampedEnd; y += 2)
    {
        const uint8_t* row0 = bgra + y * srcStride;
        const uint8_t* row1 = (y + 1 < h) ? (row0 + srcStride) : row0;

        uint8_t* yRow0 = yPlane + y * w;
        uint8_t* uvRow = uvPlane + (y / 2) * w;

        for (size_t x = 0; x < w; x += 2)
        {
            const size_t px0 = x * 4;
            const size_t px1 = (x + 1 < w) ? ((x + 1) * 4) : px0;

            const int b00 = row0[px0 + 0], g00 = row0[px0 + 1], r00 = row0[px0 + 2];
            const int b01 = row0[px1 + 0], g01 = row0[px1 + 1], r01 = row0[px1 + 2];
            const int b10 = row1[px0 + 0], g10 = row1[px0 + 1], r10 = row1[px0 + 2];
            const int b11 = row1[px1 + 0], g11 = row1[px1 + 1], r11 = row1[px1 + 2];

            yRow0[x + 0] = ClampRangeU8(((66 * r00 + 129 * g00 + 25 * b00 + 128) >> 8) + 16, 16, 235);
            if (x + 1 < w) yRow0[x + 1] = ClampRangeU8(((66 * r01 + 129 * g01 + 25 * b01 + 128) >> 8) + 16, 16, 235);
            if (y + 1 < clampedEnd)
            {
                uint8_t* yRow1 = yPlane + (y + 1) * w;
                yRow1[x + 0] = ClampRangeU8(((66 * r10 + 129 * g10 + 25 * b10 + 128) >> 8) + 16, 16, 235);
                if (x + 1 < w) yRow1[x + 1] = ClampRangeU8(((66 * r11 + 129 * g11 + 25 * b11 + 128) >> 8) + 16, 16, 235);
            }

            const int rAvg = (r00 + r01 + r10 + r11 + 2) >> 2;
            const int gAvg = (g00 + g01 + g10 + g11 + 2) >> 2;
            const int bAvg = (b00 + b01 + b10 + b11 + 2) >> 2;

            uvRow[x + 0] = ClampRangeU8(((-38 * rAvg - 74 * gAvg + 112 * bAvg + 128) >> 8) + 128, 16, 240);
            if (x + 1 < w) uvRow[x + 1] = ClampRangeU8(((112 * rAvg - 94 * gAvg - 18 * bAvg + 128) >> 8) + 128, 16, 240);
        }
    }
}

struct Nv12WorkerPool
{
    std::mutex mtx;
    std::condition_variable cvStart;
    std::condition_variable cvDone;
    bool stop = false;
    uint64_t generation = 0;
    uint64_t completed = 0;

    const uint8_t* bgra = nullptr;
    int width = 0;
    int height = 0;
    uint8_t* nv12Dst = nullptr;
    size_t yStart = 0;
    size_t yEnd = 0;

    std::thread worker;

    Nv12WorkerPool()
    {
        worker = std::thread([this]() {
            uint64_t lastGen = 0;
            while (true)
            {
                const uint8_t* src = nullptr;
                int w = 0, h = 0;
                uint8_t* dst = nullptr;
                size_t ys = 0, ye = 0;

                {
                    std::unique_lock<std::mutex> lock(mtx);
                    cvStart.wait(lock, [&]() { return stop || generation != lastGen; });
                    if (stop) return;
                    lastGen = generation;
                    src = bgra;
                    w = width;
                    h = height;
                    dst = nv12Dst;
                    ys = yStart;
                    ye = yEnd;
                }

                ConvertBgraToNv12Range(src, w, h, dst, ys, ye);

                {
                    std::lock_guard<std::mutex> lock(mtx);
                    completed = lastGen;
                }
                cvDone.notify_one();
            }
        });
    }

    ~Nv12WorkerPool()
    {
        Stop();
    }

    void Stop()
    {
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (stop) return;
            stop = true;
            ++generation;
        }
        cvStart.notify_one();
        if (worker.joinable())
        {
            worker.join();
        }
    }

    uint64_t DispatchRange(const uint8_t* src, int w, int h, uint8_t* dst, size_t ys, size_t ye)
    {
        uint64_t targetGen = 0;
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (stop) return 0;
            bgra = src;
            width = w;
            height = h;
            nv12Dst = dst;
            yStart = ys;
            yEnd = ye;
            targetGen = ++generation;
        }
        cvStart.notify_one();
        return targetGen;
    }

    void WaitRange(uint64_t targetGen)
    {
        if (targetGen == 0) return;
        std::unique_lock<std::mutex> lock(mtx);
        cvDone.wait(lock, [&]() { return stop || completed >= targetGen; });
    }

    void RunRange(const uint8_t* src, int w, int h, uint8_t* dst, size_t ys, size_t ye)
    {
        const uint64_t gen = DispatchRange(src, w, h, dst, ys, ye);
        WaitRange(gen);
    }

};

static constexpr int kMaxNv12Slots = 8;
static std::mutex g_nv12PoolMtx;
static Nv12WorkerPool* g_nv12Pools[kMaxNv12Slots] = {};
static std::atomic<bool> g_nv12PoolShuttingDown{false};

static Nv12WorkerPool* GetNv12WorkerPool(int slotIndex) noexcept
{
    if (slotIndex < 0 || slotIndex >= kMaxNv12Slots)
    {
        return nullptr;
    }
    if (g_nv12PoolShuttingDown.load(std::memory_order_acquire))
    {
        return nullptr;
    }
    if (Nv12WorkerPool* fast = g_nv12Pools[slotIndex])
    {
        return fast;
    }

    std::lock_guard<std::mutex> lock(g_nv12PoolMtx);
    if (g_nv12PoolShuttingDown.load(std::memory_order_acquire))
    {
        return nullptr;
    }
    if (!g_nv12Pools[slotIndex])
    {
        g_nv12Pools[slotIndex] = new (std::nothrow) Nv12WorkerPool();
    }
    return g_nv12Pools[slotIndex];
}

static void ShutdownNv12WorkerPool() noexcept
{
    g_nv12PoolShuttingDown.store(true, std::memory_order_release);
    Nv12WorkerPool* localPools[kMaxNv12Slots] = {};
    {
        std::lock_guard<std::mutex> lock(g_nv12PoolMtx);
        for (int i = 0; i < kMaxNv12Slots; ++i)
        {
            localPools[i] = g_nv12Pools[i];
            g_nv12Pools[i] = nullptr;
        }
    }
    for (int i = 0; i < kMaxNv12Slots; ++i)
    {
        if (localPools[i])
        {
            localPools[i]->Stop();
            delete localPools[i];
        }
    }
}


// ConvertBgraToNv12Direct を slotIndex を受け取れる形にする（既存呼び出しは -1 で互換維持）
static void ConvertBgraToNv12Direct(
    const uint8_t* bgra,
    int width,
    int height,
    uint8_t* nv12Dst,
    int slotIndex = -1) noexcept
{
    const size_t h = static_cast<size_t>(height);
    if (height >= 540)
    {
        const size_t mid = (h / 4) * 2; // 偶数行で分割
        if (Nv12WorkerPool* pool = GetNv12WorkerPool(slotIndex))
        {
            const uint64_t gen = pool->DispatchRange(bgra, width, height, nv12Dst, 0, mid);
            ConvertBgraToNv12Range(bgra, width, height, nv12Dst, mid, h);
            pool->WaitRange(gen);
            return;
        }

        std::thread worker(ConvertBgraToNv12Range, bgra, width, height, nv12Dst, 0, mid);
        ConvertBgraToNv12Range(bgra, width, height, nv12Dst, mid, h);
        worker.join();
        return;
    }

    ConvertBgraToNv12Range(bgra, width, height, nv12Dst, 0, h);
}


class SampleSinkPin;

class SampleSinkFilter final : public IBaseFilter
{
public:
    SampleSinkFilter() : m_ref(1), m_state(State_Stopped), m_clock(nullptr), m_graph(nullptr), m_pin(nullptr) {}
    ~SampleSinkFilter();

    void SetPin(SampleSinkPin* pin) { m_pin = pin; }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override { return m_ref.fetch_add(1, std::memory_order_acq_rel) + 1; }
    ULONG STDMETHODCALLTYPE Release() override;

    // IPersist / IMediaFilter
    HRESULT STDMETHODCALLTYPE GetClassID(CLSID* pClassID) override
    {
        if (!pClassID) return E_POINTER;
        *pClassID = GUID_NULL;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Stop() override { m_state = State_Stopped; return S_OK; }
    HRESULT STDMETHODCALLTYPE Pause() override { m_state = State_Paused; return S_OK; }
    HRESULT STDMETHODCALLTYPE Run(REFERENCE_TIME) override { m_state = State_Running; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetState(DWORD, FILTER_STATE* State) override
    {
        if (!State) return E_POINTER;
        *State = m_state;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetSyncSource(IReferenceClock* pClock) override;
    HRESULT STDMETHODCALLTYPE GetSyncSource(IReferenceClock** pClock) override;

    // IBaseFilter
    HRESULT STDMETHODCALLTYPE EnumPins(IEnumPins** ppEnum) override;
    HRESULT STDMETHODCALLTYPE FindPin(LPCWSTR Id, IPin** ppPin) override;
    HRESULT STDMETHODCALLTYPE QueryFilterInfo(FILTER_INFO* pInfo) override;
    HRESULT STDMETHODCALLTYPE JoinFilterGraph(IFilterGraph* pGraph, LPCWSTR pName) override;
    HRESULT STDMETHODCALLTYPE QueryVendorInfo(LPWSTR* pVendorInfo) override
    {
        if (!pVendorInfo) return E_POINTER;
        *pVendorInfo = nullptr;
        return E_NOTIMPL;
    }

private:
    std::atomic<ULONG> m_ref;
    FILTER_STATE m_state;
    IReferenceClock* m_clock;
    IFilterGraph* m_graph;
    SampleSinkPin* m_pin;
    std::wstring m_name;
};

class SimpleAllocator final : public IMemAllocator
{
public:
    SimpleAllocator() : m_ref(1) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IMemAllocator)
        {
            *ppv = static_cast<IMemAllocator*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return m_ref.fetch_add(1, std::memory_order_acq_rel) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG prev = m_ref.fetch_sub(1, std::memory_order_acq_rel);
        ULONG next = prev - 1;
        if (next == 0) delete this;
        return next;
    }

    HRESULT STDMETHODCALLTYPE SetProperties(ALLOCATOR_PROPERTIES* pRequest, ALLOCATOR_PROPERTIES* pActual) override
    {
        std::printf("[CaptureBridge] Alloc::SetProperties reqBuf=%ld reqCnt=%ld\n",
            pRequest ? pRequest->cbBuffer : -1L, pRequest ? pRequest->cBuffers : -1L);
        std::fflush(stdout);
        if (!pRequest || !pActual) return E_POINTER;
        std::lock_guard<std::mutex> lock(m_mtx);
        if (m_committed) return VFW_E_ALREADY_COMMITTED;

        const long minBuf = 3840L * 2160L * 4L;
        m_props.cBuffers = (pRequest->cBuffers >= 4) ? pRequest->cBuffers : 4;
        m_props.cbBuffer = (pRequest->cbBuffer >= minBuf) ? pRequest->cbBuffer : minBuf;
        m_props.cbAlign  = (pRequest->cbAlign > 0) ? pRequest->cbAlign : 1;
        m_props.cbPrefix = pRequest->cbPrefix;
        *pActual = m_props;
        std::printf("[CaptureBridge] Alloc::SetProperties actualBuf=%ld actualCnt=%ld\n",
            m_props.cbBuffer, m_props.cBuffers);
        std::fflush(stdout);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetProperties(ALLOCATOR_PROPERTIES* pProps) override
    {
        if (!pProps) return E_POINTER;
        std::lock_guard<std::mutex> lock(m_mtx);
        *pProps = m_props;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Commit() override
    {
        std::printf("[CaptureBridge] Alloc::Commit\n");
        std::fflush(stdout);
        std::lock_guard<std::mutex> lock(m_mtx);
        if (m_committed) return S_OK;
        if (m_props.cBuffers <= 0 || m_props.cbBuffer <= 0) return E_FAIL;

        m_pool.resize(static_cast<size_t>(m_props.cBuffers) * static_cast<size_t>(m_props.cbBuffer));
        m_cursor = 0;
        m_committed = true;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Decommit() override
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_committed = false;
        m_pool.clear();
        m_cursor = 0;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetBuffer(IMediaSample** ppBuffer, REFERENCE_TIME*, REFERENCE_TIME*, DWORD) override;
    HRESULT STDMETHODCALLTYPE ReleaseBuffer(IMediaSample* pBuffer) override;

private:
    friend class SampleSinkPin;
    std::atomic<ULONG> m_ref;
    std::mutex m_mtx;
    bool m_committed = false;
    size_t m_cursor = 0;
    ALLOCATOR_PROPERTIES m_props{};
    std::vector<uint8_t> m_pool;
};

class SimpleMediaSample final : public IMediaSample
{
public:
    SimpleMediaSample(SimpleAllocator* alloc, uint8_t* ptr, long capacity)
        : m_ref(1), m_alloc(alloc), m_ptr(ptr), m_capacity(capacity), m_actual(capacity)
    {
        if (m_alloc) m_alloc->AddRef();
    }

    ~SimpleMediaSample()
    {
        SafeRelease(m_alloc);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IMediaSample || riid == IID_IMediaSample2)
        {
            *ppv = static_cast<IMediaSample*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return m_ref.fetch_add(1, std::memory_order_acq_rel) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG prev = m_ref.fetch_sub(1, std::memory_order_acq_rel);
        ULONG next = prev - 1;
        if (next == 0)
        {
            if (m_alloc) m_alloc->ReleaseBuffer(this);
            delete this;
        }
        return next;
    }

    HRESULT STDMETHODCALLTYPE GetPointer(BYTE** ppBuffer) override
    {
        if (!ppBuffer) return E_POINTER;
        *ppBuffer = m_ptr;
        return S_OK;
    }

    long STDMETHODCALLTYPE GetSize() override { return m_capacity; }

    HRESULT STDMETHODCALLTYPE GetTime(REFERENCE_TIME* pTimeStart, REFERENCE_TIME* pTimeEnd) override
    {
        if (!m_hasTime) return VFW_E_SAMPLE_TIME_NOT_SET;
        if (pTimeStart) *pTimeStart = m_start;
        if (pTimeEnd) *pTimeEnd = m_end;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetTime(REFERENCE_TIME* pTimeStart, REFERENCE_TIME* pTimeEnd) override
    {
        if (pTimeStart && pTimeEnd)
        {
            m_hasTime = true;
            m_start = *pTimeStart;
            m_end = *pTimeEnd;
        }
        else
        {
            m_hasTime = false;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE IsSyncPoint() override { return m_sync ? S_OK : S_FALSE; }
    HRESULT STDMETHODCALLTYPE SetSyncPoint(BOOL bIsSyncPoint) override { m_sync = (bIsSyncPoint != FALSE); return S_OK; }
    HRESULT STDMETHODCALLTYPE IsPreroll() override { return m_preroll ? S_OK : S_FALSE; }
    HRESULT STDMETHODCALLTYPE SetPreroll(BOOL bIsPreroll) override { m_preroll = (bIsPreroll != FALSE); return S_OK; }
    long STDMETHODCALLTYPE GetActualDataLength() override { return m_actual; }
    HRESULT STDMETHODCALLTYPE SetActualDataLength(long len) override
    {
        if (len < 0 || len > m_capacity) return E_INVALIDARG;
        m_actual = len;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetMediaType(AM_MEDIA_TYPE** ppMediaType) override
    {
        if (!ppMediaType) return E_POINTER;
        *ppMediaType = nullptr;
        return S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE SetMediaType(AM_MEDIA_TYPE*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE IsDiscontinuity() override { return m_disc ? S_OK : S_FALSE; }
    HRESULT STDMETHODCALLTYPE SetDiscontinuity(BOOL bDiscontinuity) override { m_disc = (bDiscontinuity != FALSE); return S_OK; }

    HRESULT STDMETHODCALLTYPE GetMediaTime(LONGLONG* pStart, LONGLONG* pEnd) override
    {
        if (!m_hasMediaTime) return VFW_E_MEDIA_TIME_NOT_SET;
        if (pStart) *pStart = m_mtStart;
        if (pEnd) *pEnd = m_mtEnd;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetMediaTime(LONGLONG* pStart, LONGLONG* pEnd) override
    {
        if (pStart && pEnd)
        {
            m_hasMediaTime = true;
            m_mtStart = *pStart;
            m_mtEnd = *pEnd;
        }
        else
        {
            m_hasMediaTime = false;
        }
        return S_OK;
    }

private:
    std::atomic<ULONG> m_ref;
    SimpleAllocator* m_alloc;
    uint8_t* m_ptr;
    long m_capacity;
    long m_actual;
    bool m_hasTime = false;
    REFERENCE_TIME m_start = 0;
    REFERENCE_TIME m_end = 0;
    bool m_sync = false;
    bool m_preroll = false;
    bool m_disc = false;
    bool m_hasMediaTime = false;
    LONGLONG m_mtStart = 0;
    LONGLONG m_mtEnd = 0;
};

HRESULT SimpleAllocator::GetBuffer(IMediaSample** ppBuffer, REFERENCE_TIME*, REFERENCE_TIME*, DWORD)
{
    std::printf("[CaptureBridge] Alloc::GetBuffer\n");
    std::fflush(stdout);

    if (!ppBuffer) return E_POINTER;
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_committed || m_pool.empty()) return VFW_E_NOT_COMMITTED;

    size_t idx = m_cursor % static_cast<size_t>(m_props.cBuffers);
    m_cursor++;
    uint8_t* ptr = m_pool.data() + idx * static_cast<size_t>(m_props.cbBuffer);
    *ppBuffer = new SimpleMediaSample(this, ptr, m_props.cbBuffer);
    return S_OK;
}

HRESULT SimpleAllocator::ReleaseBuffer(IMediaSample*)
{
    return S_OK;
}

struct CaptureState
{
    std::mutex mtx;
    IGraphBuilder* graph = nullptr;
    ICaptureGraphBuilder2* builder = nullptr;
    IMediaControl* control = nullptr;
    IBaseFilter* capFilter = nullptr;
    SampleSinkPin* sinkPin = nullptr;
    IPin* capOutPin = nullptr;

    std::atomic<uint64_t> frameCount{0};
    std::atomic<int64_t> lastTimestamp{0};
    int width = 0;
    int height = 0;
    uint32_t subtypeFourcc = 0;
    std::vector<uint8_t> latestFrame;
};

static CaptureState g_state;
static std::atomic<bool> g_reconnecting{false};
static CbStartOptions g_lastOptions{ 0, 3840, 2160, 23.98, CB_FMT_UNKNOWN, 0, 3, 500 };
static bool g_hasLastOptions = false;
static HRESULT g_lastCoInitHr = E_FAIL;

struct QueuedRawFrame
{
    std::vector<uint8_t> data;
    int width = 0;
    int height = 0;
    uint32_t subtypeFourcc = 0;
    int64_t timestamp = 0;
    uint64_t frameCount = 0;
};

struct FrameRingBuffer
{
//    static constexpr size_t kCapacity = 24;
//    static constexpr size_t kCapacity = 96;
//    static constexpr size_t kCapacity = 128;
    static constexpr size_t kCapacity = 132;
    mutable std::mutex mtx;
    std::array<QueuedRawFrame, kCapacity> slots{};
    size_t head = 0;
    size_t tail = 0;
    size_t count = 0;
    uint64_t pushCount = 0;
    uint64_t popCount = 0;
    uint64_t droppedOnPush = 0;

    void Clear()
    {
        std::lock_guard<std::mutex> lock(mtx);
        head = 0;
        tail = 0;
        count = 0;
    }

    void Push(const uint8_t* src, size_t bytes, int w, int h, uint32_t fcc, int64_t ts, uint64_t frameNo)
    {
        if (!src || bytes == 0 || w <= 0 || h <= 0) return;
        std::lock_guard<std::mutex> lock(mtx);

        if (count == kCapacity)
        {
            tail = (tail + 1) % kCapacity;
            count--;
            droppedOnPush++;
        }

        QueuedRawFrame& slot = slots[head];
        if (slot.data.size() != bytes)
        {
            slot.data.resize(bytes);
        }
        std::memcpy(slot.data.data(), src, bytes);
        slot.width = w;
        slot.height = h;
        slot.subtypeFourcc = fcc;
        slot.timestamp = ts;
        slot.frameCount = frameNo;

        head = (head + 1) % kCapacity;
        count++;
        pushCount++;
    }

    bool Pop(QueuedRawFrame& out)
    {
        std::lock_guard<std::mutex> lock(mtx);
        if (count == 0) return false;

        QueuedRawFrame& slot = slots[tail];
        out.data.swap(slot.data); // out の既存バッファを slot へ返却（capacity を維持）
        out.width = slot.width;
        out.height = slot.height;
        out.subtypeFourcc = slot.subtypeFourcc;
        out.timestamp = slot.timestamp;
        out.frameCount = slot.frameCount;

        tail = (tail + 1) % kCapacity;
        count--;
        popCount++;
        return true;
    }

    void GetStats(uint64_t* outPush, uint64_t* outPop, uint64_t* outDrop, int32_t* outQueued) const
    {
        std::lock_guard<std::mutex> lock(mtx);
        if (outPush)   *outPush = pushCount;
        if (outPop)    *outPop = popCount;
        if (outDrop)   *outDrop = droppedOnPush;
        if (outQueued) *outQueued = static_cast<int32_t>(count);
    }

    void ResetStatsAndClear()
    {
        std::lock_guard<std::mutex> lock(mtx);
        head = 0;
        tail = 0;
        count = 0;
        pushCount = 0;
        popCount = 0;
        droppedOnPush = 0;
    }

};

static FrameRingBuffer g_ringBuffer;

static constexpr int32_t kCaptureSlotCount = 2;

struct MfMp4EncoderContext; // 追加

struct CaptureSlot
{
    CaptureState state;
    FrameRingBuffer ringBuffer;
    CbStartOptions lastOptions{ 0, 3840, 2160, 23.98, CB_FMT_UNKNOWN, 0, 3, 500 };
    bool hasLastOptions = false;
    HRESULT lastCoInitHr = E_FAIL;
    std::atomic<bool> reconnecting{false};
    MfMp4EncoderContext* encoderCtx = nullptr;
};

static std::array<CaptureSlot, kCaptureSlotCount> g_slots;

static CaptureSlot* GetSlot(int32_t slotIndex) noexcept
{
    if (slotIndex < 0 || slotIndex >= kCaptureSlotCount) return nullptr;
    return &g_slots[static_cast<size_t>(slotIndex)];
}


class SampleSinkPin final : public IPin, public IMemInputPin
{
public:
    SampleSinkPin(SampleSinkFilter* filter, CaptureSlot* slot = nullptr)
        : m_ref(1), m_filter(filter), m_slot(slot ? slot : &g_slots[0])
    {
        if (m_filter) m_filter->AddRef();
        m_alloc = new SimpleAllocator();
    }

    ~SampleSinkPin()
    {
        ClearConnectedMediaType();
        SafeRelease(m_connected);
        SafeRelease(m_alloc);
        SafeRelease(m_filter);
    }

    void ClearConnectedMediaType()
    {
        if (m_hasMt)
        {
            if (m_mt.cbFormat != 0 && m_mt.pbFormat)
            {
                CoTaskMemFree(m_mt.pbFormat);
                m_mt.pbFormat = nullptr;
                m_mt.cbFormat = 0;
            }
            if (m_mt.pUnk)
            {
                m_mt.pUnk->Release();
                m_mt.pUnk = nullptr;
            }
            m_hasMt = false;
        }
    }

    HRESULT StoreConnectedMediaType(const AM_MEDIA_TYPE* pmt)
    {
        if (!pmt) return E_POINTER;
        ClearConnectedMediaType();
        m_mt = *pmt;
        m_mt.pUnk = nullptr;
        if (pmt->cbFormat > 0 && pmt->pbFormat)
        {
            m_mt.pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(pmt->cbFormat));
            if (!m_mt.pbFormat) return E_OUTOFMEMORY;
            std::memcpy(m_mt.pbFormat, pmt->pbFormat, pmt->cbFormat);
        }
        else
        {
            m_mt.pbFormat = nullptr;
            m_mt.cbFormat = 0;
        }
        m_hasMt = true;
        SetActiveMediaType(&m_mt);
        return S_OK;
    }

    void SetActiveMediaType(const AM_MEDIA_TYPE* pmt)
    {
        if (!pmt) return;
        CaptureState& st = m_slot->state;
        std::lock_guard<std::mutex> lock(st.mtx);
        if (pmt->subtype != GUID_NULL)
        {
            st.subtypeFourcc = pmt->subtype.Data1;
        }

        if (pmt->formattype == FORMAT_VideoInfo && pmt->pbFormat && pmt->cbFormat >= sizeof(VIDEOINFOHEADER))
        {
            auto* vih = reinterpret_cast<const VIDEOINFOHEADER*>(pmt->pbFormat);
            if (vih->bmiHeader.biWidth > 0) st.width = vih->bmiHeader.biWidth;
            if (vih->bmiHeader.biHeight != 0) st.height = std::abs(vih->bmiHeader.biHeight);
        }
        else if (pmt->formattype == FORMAT_VideoInfo2 && pmt->pbFormat && pmt->cbFormat >= sizeof(VIDEOINFOHEADER2))
        {
            auto* vih2 = reinterpret_cast<const VIDEOINFOHEADER2*>(pmt->pbFormat);
            if (vih2->bmiHeader.biWidth > 0) st.width = vih2->bmiHeader.biWidth;
            if (vih2->bmiHeader.biHeight != 0) st.height = std::abs(vih2->bmiHeader.biHeight);
        }
        else if (pmt->pbFormat && pmt->cbFormat >= sizeof(BITMAPINFOHEADER))
        {
            auto* bih = reinterpret_cast<const BITMAPINFOHEADER*>(pmt->pbFormat);
            if (bih->biWidth > 0) st.width = bih->biWidth;
            if (bih->biHeight != 0) st.height = std::abs(bih->biHeight);
        }
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IPin)
        {
            *ppv = static_cast<IPin*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == IID_IMemInputPin)
        {
            *ppv = static_cast<IMemInputPin*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return m_ref.fetch_add(1, std::memory_order_acq_rel) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG prev = m_ref.fetch_sub(1, std::memory_order_acq_rel);
        ULONG next = prev - 1;
        if (next == 0) delete this;
        return next;
    }

    // IPin
    HRESULT STDMETHODCALLTYPE Connect(IPin* pReceivePin, const AM_MEDIA_TYPE* pmt) override
    {
        if (!pReceivePin) return E_POINTER;
        if (pmt)
        {
            HRESULT hrAcc = QueryAccept(pmt);
            if (hrAcc != S_OK) return VFW_E_TYPE_NOT_ACCEPTED;
        }
        SafeRelease(m_connected);
        m_connected = pReceivePin;
        m_connected->AddRef();
        if (pmt)
        {
            HRESULT hrMt = StoreConnectedMediaType(pmt);
            if (FAILED(hrMt)) return hrMt;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ReceiveConnection(IPin* pConnector, const AM_MEDIA_TYPE* pmt) override
    {
        std::printf("[CaptureBridge] Sink::ReceiveConnection pmt=%p\n", pmt);
        std::fflush(stdout);
        if (!pConnector) return E_POINTER;
        if (pmt)
        {
            HRESULT hrAcc = QueryAccept(pmt);
            if (hrAcc != S_OK) return VFW_E_TYPE_NOT_ACCEPTED;
        }
        SafeRelease(m_connected);
        m_connected = pConnector;
        m_connected->AddRef();
        if (pmt)
        {
            HRESULT hrMt = StoreConnectedMediaType(pmt);
            if (FAILED(hrMt)) return hrMt;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Disconnect() override
    {
        ClearConnectedMediaType();
        SafeRelease(m_connected);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ConnectedTo(IPin** pPin) override
    {
        if (!pPin) return E_POINTER;
        if (!m_connected) return VFW_E_NOT_CONNECTED;
        *pPin = m_connected;
        (*pPin)->AddRef();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ConnectionMediaType(AM_MEDIA_TYPE* pmt) override
    {
        if (!pmt) return E_POINTER;
        if (!m_connected || !m_hasMt) return VFW_E_NOT_CONNECTED;
        *pmt = m_mt;
        pmt->pUnk = nullptr;
        if (m_mt.cbFormat > 0 && m_mt.pbFormat)
        {
            pmt->pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(m_mt.cbFormat));
            if (!pmt->pbFormat) return E_OUTOFMEMORY;
            std::memcpy(pmt->pbFormat, m_mt.pbFormat, m_mt.cbFormat);
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryPinInfo(PIN_INFO* pInfo) override
    {
        std::printf("[CaptureBridge] Sink::QueryPinInfo\n");
        std::fflush(stdout);
        if (!pInfo) return E_POINTER;
        pInfo->pFilter = m_filter;
        if (pInfo->pFilter) pInfo->pFilter->AddRef();
        pInfo->dir = PINDIR_INPUT;
        wcscpy_s(pInfo->achName, L"SinkIn");
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryDirection(PIN_DIRECTION* pPinDir) override
    {
        if (!pPinDir) return E_POINTER;
        *pPinDir = PINDIR_INPUT;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryId(LPWSTR* Id) override
    {
        if (!Id) return E_POINTER;
        *Id = static_cast<LPWSTR>(CoTaskMemAlloc(sizeof(L"SinkIn")));
        if (!*Id) return E_OUTOFMEMORY;
        wcscpy_s(*Id, _countof(L"SinkIn"), L"SinkIn");
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryAccept(const AM_MEDIA_TYPE* pmt) override
    {
        if (!pmt) return E_POINTER;
        std::printf("[CaptureBridge] Sink::QueryAccept major.Data1=0x%08lX fmt.Data1=0x%08lX\n",
            static_cast<unsigned long>(pmt->majortype.Data1),
            static_cast<unsigned long>(pmt->formattype.Data1));
        std::fflush(stdout);
        if (pmt->majortype != MEDIATYPE_Video) return S_FALSE;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE EnumMediaTypes(IEnumMediaTypes** ppEnum) override
    {
        if (!ppEnum) return E_POINTER;
        *ppEnum = nullptr;
        return VFW_E_NO_ACCEPTABLE_TYPES;
    }

    HRESULT STDMETHODCALLTYPE QueryInternalConnections(IPin**, ULONG*) override
    {
        std::printf("[CaptureBridge] Sink::QueryInternalConnections\n");
        std::fflush(stdout);
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE EndOfStream() override
    {
        std::printf("[CaptureBridge] Sink::EndOfStream\n");
        std::fflush(stdout);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE BeginFlush() override
    {
        std::printf("[CaptureBridge] Sink::BeginFlush\n");
        std::fflush(stdout);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE EndFlush() override
    {
        std::printf("[CaptureBridge] Sink::EndFlush\n");
        std::fflush(stdout);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) override
    {
        std::printf("[CaptureBridge] Sink::NewSegment\n");
        std::fflush(stdout);
        return S_OK;
    }

    // IMemInputPin
    HRESULT STDMETHODCALLTYPE GetAllocator(IMemAllocator** ppAllocator) override
    {
        std::printf("[CaptureBridge] Sink::GetAllocator\n");
        std::fflush(stdout);
        if (!ppAllocator) return E_POINTER;
        *ppAllocator = m_alloc;
        m_alloc->AddRef();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE NotifyAllocator(IMemAllocator* pAllocator, BOOL bReadOnly) override
    {
        std::printf("[CaptureBridge] Sink::NotifyAllocator alloc=%p ro=%d\n", pAllocator, bReadOnly);
        std::fflush(stdout);
        if (!pAllocator) return E_POINTER;
        SafeRelease(m_alloc);
        m_alloc = pAllocator;
        m_alloc->AddRef();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetAllocatorRequirements(ALLOCATOR_PROPERTIES* pProps) override
    {
        std::printf("[CaptureBridge] Sink::GetAllocatorRequirements\n");
        std::fflush(stdout);
        if (!pProps) return E_POINTER;
        pProps->cBuffers = 4;
        pProps->cbBuffer = 3840 * 2160 * 4;
        pProps->cbAlign = 1;
        pProps->cbPrefix = 0;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Receive(IMediaSample* pSample) override
    {
        if (!pSample) return E_POINTER;

        CaptureState& st = m_slot->state;
        FrameRingBuffer& rb = m_slot->ringBuffer;

        if (m_hasMt)
        {
            bool needMt = false;
            {
                std::lock_guard<std::mutex> lock(st.mtx);
                needMt = (st.width <= 0 || st.height <= 0 || st.subtypeFourcc == 0);
            }
            if (needMt)
            {
                SetActiveMediaType(&m_mt);
            }
        }

        BYTE* pData = nullptr;
        HRESULT hr = pSample->GetPointer(&pData);
        long len = pSample->GetActualDataLength();
        if (FAILED(hr) || !pData || len <= 0) return S_OK;

        REFERENCE_TIME tStart = 0, tEnd = 0;
        if (SUCCEEDED(pSample->GetTime(&tStart, &tEnd)))
        {
            st.lastTimestamp.store(static_cast<int64_t>(tStart), std::memory_order_relaxed);
        }

        int curW = 0, curH = 0;
        uint32_t curFcc = 0;
        {
            std::lock_guard<std::mutex> lock(st.mtx);
            curW = st.width;
            curH = st.height;
            curFcc = st.subtypeFourcc;
        }

        uint64_t n = st.frameCount.fetch_add(1, std::memory_order_relaxed) + 1;

        rb.Push(
            pData,
            static_cast<size_t>(len),
            curW,
            curH,
            curFcc,
            static_cast<int64_t>(tStart),
            n);


        if ((n & 1ULL) == 0)
        {
            std::lock_guard<std::mutex> lock(st.mtx);
            if (static_cast<long>(st.latestFrame.size()) != len)
            {
                st.latestFrame.resize(static_cast<size_t>(len));
            }
            std::memcpy(st.latestFrame.data(), pData, static_cast<size_t>(len));
        }

        if (n <= 5 || (n % 24 == 0))
        {
            std::printf("[CaptureBridge] Sample #%llu len=%ld ts=%lld\n",
                static_cast<unsigned long long>(n), len, static_cast<long long>(tStart));
            std::fflush(stdout);
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ReceiveMultiple(IMediaSample** pSamples, long nSamples, long* nSamplesProcessed) override
    {
        if (!pSamples || !nSamplesProcessed) return E_POINTER;
        long done = 0;
        for (long i = 0; i < nSamples; i++)
        {
            if (FAILED(Receive(pSamples[i]))) break;
            done++;
        }
        *nSamplesProcessed = done;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ReceiveCanBlock() override { return S_OK; }

private:
    std::atomic<ULONG> m_ref;
    IPin* m_connected = nullptr;
    IMemAllocator* m_alloc = nullptr;
    AM_MEDIA_TYPE m_mt{};
    bool m_hasMt = false;
    SampleSinkFilter* m_filter = nullptr;
    CaptureSlot* m_slot = nullptr;
};

static void FreeMediaTypeStruct(AM_MEDIA_TYPE* pmt)
{
    if (!pmt) return;
    if (pmt->cbFormat != 0 && pmt->pbFormat)
    {
        CoTaskMemFree(pmt->pbFormat);
        pmt->pbFormat = nullptr;
        pmt->cbFormat = 0;
    }
    if (pmt->pUnk)
    {
        pmt->pUnk->Release();
        pmt->pUnk = nullptr;
    }
    CoTaskMemFree(pmt);
}

static bool CbApplyFpsToMediaType(AM_MEDIA_TYPE* pmt, double targetFps)
{
    if (pmt == nullptr || targetFps <= 0.0)
    {
        return false;
    }

    const REFERENCE_TIME frameInterval =
        static_cast<REFERENCE_TIME>(std::llround(10000000.0 / targetFps));

    if (pmt->formattype == FORMAT_VideoInfo &&
        pmt->cbFormat >= sizeof(VIDEOINFOHEADER) &&
        pmt->pbFormat != nullptr)
    {
        auto* vih = reinterpret_cast<VIDEOINFOHEADER*>(pmt->pbFormat);
        vih->AvgTimePerFrame = frameInterval;
        return true;
    }

    if (pmt->formattype == FORMAT_VideoInfo2 &&
        pmt->cbFormat >= sizeof(VIDEOINFOHEADER2) &&
        pmt->pbFormat != nullptr)
    {
        auto* vih2 = reinterpret_cast<VIDEOINFOHEADER2*>(pmt->pbFormat);
        vih2->AvgTimePerFrame = frameInterval;
        return true;
    }

    return false;
}

static bool ApplyBestMediaTypeEx(
    IPin* pin,
    int targetW,
    int targetH,
    double targetFps,
    const GUID& preferredSubtype)
{
    IAMStreamConfig* pConfig = nullptr;
    if (FAILED(pin->QueryInterface(IID_IAMStreamConfig, reinterpret_cast<void**>(&pConfig))) || !pConfig)
    {
        return false;
    }

    int count = 0, capSize = 0;
    if (FAILED(pConfig->GetNumberOfCapabilities(&count, &capSize)) || count <= 0)
    {
        SafeRelease(pConfig);
        return false;
    }

    std::vector<BYTE> scc(static_cast<size_t>(capSize));
    int bestIdx = -1;
    double bestScore = 1e18;
    const double targetAvgTime = (targetFps > 0.0) ? (10000000.0 / targetFps) : (10000000.0 / 23.976024);

    for (int i = 0; i < count; i++)
    {
        AM_MEDIA_TYPE* pmt = nullptr;
        if (FAILED(pConfig->GetStreamCaps(i, &pmt, scc.data())) || !pmt) continue;

        int w = 0, h = 0;
        double avgTime = 0.0;
        bool ok = false;

        if (pmt->formattype == FORMAT_VideoInfo && pmt->pbFormat && pmt->cbFormat >= sizeof(VIDEOINFOHEADER))
        {
            auto* vih = reinterpret_cast<const VIDEOINFOHEADER*>(pmt->pbFormat);
            w = vih->bmiHeader.biWidth;
            h = std::abs(vih->bmiHeader.biHeight);
            avgTime = static_cast<double>(vih->AvgTimePerFrame);
            ok = true;
        }
        else if (pmt->formattype == FORMAT_VideoInfo2 && pmt->pbFormat && pmt->cbFormat >= sizeof(VIDEOINFOHEADER2))
        {
            auto* vih2 = reinterpret_cast<const VIDEOINFOHEADER2*>(pmt->pbFormat);
            w = vih2->bmiHeader.biWidth;
            h = std::abs(vih2->bmiHeader.biHeight);
            avgTime = static_cast<double>(vih2->AvgTimePerFrame);
            ok = true;
        }

        if (ok && w > 0 && h > 0)
        {
            const double resPenalty = std::abs(w - targetW) * 100.0 + std::abs(h - targetH) * 100.0;
            const double fpsPenalty = (avgTime > 0.0) ? std::abs(avgTime - targetAvgTime) * 0.01 : 5000.0;
            const double subtypePenalty =
                (preferredSubtype != GUID_NULL && pmt->subtype != preferredSubtype) ? 50000.0 : 0.0;

            const double score = resPenalty + fpsPenalty + subtypePenalty;
            if (score < bestScore)
            {
                bestScore = score;
                bestIdx = i;
            }
        }
        FreeMediaTypeStruct(pmt);
    }

    bool setOk = false;
    if (bestIdx >= 0)
    {
        AM_MEDIA_TYPE* chosen = nullptr;
        if (SUCCEEDED(pConfig->GetStreamCaps(bestIdx, &chosen, scc.data())) && chosen)
        {
            if (targetFps > 0.0)
            {
                CbApplyFpsToMediaType(chosen, targetFps);
            }

            const HRESULT hrSet = pConfig->SetFormat(chosen);
            {
                char dbgSet[256];
                std::snprintf(dbgSet, sizeof(dbgSet),
                    "[CB-SetFormat] hr=0x%08lX idx=%d targetFps=%.2f interval=%lld\n",
                    static_cast<unsigned long>(hrSet),
                    bestIdx,
                    targetFps,
                    static_cast<long long>(targetFps > 0.0 ? std::llround(10000000.0 / targetFps) : 0));
                OutputDebugStringA(dbgSet);
            }

            std::printf("[CaptureBridge] SetFormat(idx=%d) subtype.Data1=0x%08lX hr=0x%08lX\n",
                bestIdx, static_cast<unsigned long>(chosen->subtype.Data1), static_cast<unsigned long>(hrSet));
            setOk = SUCCEEDED(hrSet);
            FreeMediaTypeStruct(chosen);
        }
    }

    if (!setOk && count > 0)
    {
        AM_MEDIA_TYPE* fallback = nullptr;
        if (SUCCEEDED(pConfig->GetStreamCaps(0, &fallback, scc.data())) && fallback)
        {
            if (targetFps > 0.0)
            {
                CbApplyFpsToMediaType(fallback, targetFps);
            }

            const HRESULT hrFallback = pConfig->SetFormat(fallback);
            {
                char dbgSet[256];
                std::snprintf(dbgSet, sizeof(dbgSet),
                    "[CB-SetFormat-FB] hr=0x%08lX targetFps=%.2f interval=%lld\n",
                    static_cast<unsigned long>(hrFallback),
                    targetFps,
                    static_cast<long long>(targetFps > 0.0 ? std::llround(10000000.0 / targetFps) : 0));
                OutputDebugStringA(dbgSet);
            }

            std::printf("[CaptureBridge] Fallback SetFormat(idx=0) subtype.Data1=0x%08lX hr=0x%08lX\n",
                static_cast<unsigned long>(fallback->subtype.Data1), static_cast<unsigned long>(hrFallback));
            setOk = SUCCEEDED(hrFallback);
            FreeMediaTypeStruct(fallback);
        }
    }

    SafeRelease(pConfig);
    return setOk;
}

static bool InvokePause(IMediaControl* control, HRESULT* outHr, DWORD* outExCode)
{
    __try
    {
        *outHr = control->Pause();
        return true;
    }
    __except (*outExCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER)
    {
        *outHr = E_UNEXPECTED;
        return false;
    }
}

static uint32_t FourccFromGuid(const GUID& g)
{
    return g.Data1;
}

static void PrintFourccAscii(uint32_t fourcc, char out[5])
{
    for (int i = 0; i < 4; ++i)
    {
        unsigned char c = static_cast<unsigned char>((fourcc >> (i * 8)) & 0xFF);
        out[i] = (c >= 32 && c <= 126) ? static_cast<char>(c) : '.';
    }
    out[4] = '\0';
}

static void DumpPinCapabilities(IPin* pin)
{
    if (!pin) return;
    IAMStreamConfig* pConfig = nullptr;
    if (FAILED(pin->QueryInterface(IID_IAMStreamConfig, reinterpret_cast<void**>(&pConfig))) || !pConfig)
    {
        std::printf("[CaptureBridge] IAMStreamConfig not supported on pin\n");
        return;
    }

    int count = 0, capSize = 0;
    if (FAILED(pConfig->GetNumberOfCapabilities(&count, &capSize)) || count <= 0)
    {
        SafeRelease(pConfig);
        return;
    }

    std::vector<BYTE> scc(static_cast<size_t>(capSize));
    std::printf("[CaptureBridge] === Capabilities (%d entries) ===\n", count);
    for (int i = 0; i < count; ++i)
    {
        AM_MEDIA_TYPE* pmt = nullptr;
        if (FAILED(pConfig->GetStreamCaps(i, &pmt, scc.data())) || !pmt) continue;

        int w = 0, h = 0;
        double fps = 0.0;
        if (pmt->formattype == FORMAT_VideoInfo && pmt->pbFormat && pmt->cbFormat >= sizeof(VIDEOINFOHEADER))
        {
            auto* vih = reinterpret_cast<const VIDEOINFOHEADER*>(pmt->pbFormat);
            w = vih->bmiHeader.biWidth;
            h = std::abs(vih->bmiHeader.biHeight);
            if (vih->AvgTimePerFrame > 0) fps = 10000000.0 / static_cast<double>(vih->AvgTimePerFrame);
        }
        else if (pmt->formattype == FORMAT_VideoInfo2 && pmt->pbFormat && pmt->cbFormat >= sizeof(VIDEOINFOHEADER2))
        {
            auto* vih2 = reinterpret_cast<const VIDEOINFOHEADER2*>(pmt->pbFormat);
            w = vih2->bmiHeader.biWidth;
            h = std::abs(vih2->bmiHeader.biHeight);
            if (vih2->AvgTimePerFrame > 0) fps = 10000000.0 / static_cast<double>(vih2->AvgTimePerFrame);
        }

        char fcc[5];
        PrintFourccAscii(FourccFromGuid(pmt->subtype), fcc);
        std::printf("  [%2d] %4d x %4d  %6.2f fps  subtype=0x%08lX (%s)\n",
            i, w, h, fps, static_cast<unsigned long>(pmt->subtype.Data1), fcc);

        FreeMediaTypeStruct(pmt);
    }
    std::printf("[CaptureBridge] ==================================\n");
    std::fflush(stdout);
    SafeRelease(pConfig);
}

class SinkPinEnum final : public IEnumPins
{
public:
    SinkPinEnum(IPin* pin, ULONG index = 0) : m_ref(1), m_pin(pin), m_index(index)
    {
        if (m_pin) m_pin->AddRef();
    }
    ~SinkPinEnum()
    {
        SafeRelease(m_pin);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumPins)
        {
            *ppv = static_cast<IEnumPins*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return m_ref.fetch_add(1, std::memory_order_acq_rel) + 1; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG prev = m_ref.fetch_sub(1, std::memory_order_acq_rel);
        ULONG next = prev - 1;
        if (next == 0) delete this;
        return next;
    }

    HRESULT STDMETHODCALLTYPE Next(ULONG cPins, IPin** ppPins, ULONG* pcFetched) override
    {
        if (!ppPins) return E_POINTER;
        if (pcFetched) *pcFetched = 0;
        if (cPins == 0) return S_OK;
        if (m_index == 0 && m_pin)
        {
            ppPins[0] = m_pin;
            m_pin->AddRef();
            m_index = 1;
            if (pcFetched) *pcFetched = 1;
            return (cPins == 1) ? S_OK : S_FALSE;
        }
        return S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Skip(ULONG cPins) override
    {
        if (m_index == 0 && cPins >= 1)
        {
            m_index = 1;
            return S_OK;
        }
        return S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Reset() override
    {
        m_index = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Clone(IEnumPins** ppEnum) override
    {
        if (!ppEnum) return E_POINTER;
        *ppEnum = new SinkPinEnum(m_pin, m_index);
        return S_OK;
    }

private:
    std::atomic<ULONG> m_ref;
    IPin* m_pin;
    ULONG m_index;
};

SampleSinkFilter::~SampleSinkFilter()
{
    SafeRelease(m_clock);
}

HRESULT STDMETHODCALLTYPE SampleSinkFilter::QueryInterface(REFIID riid, void** ppv)
{
    if (!ppv) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IPersist || riid == IID_IMediaFilter || riid == IID_IBaseFilter)
    {
        *ppv = static_cast<IBaseFilter*>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE SampleSinkFilter::Release()
{
    ULONG prev = m_ref.fetch_sub(1, std::memory_order_acq_rel);
    ULONG next = prev - 1;
    if (next == 0) delete this;
    return next;
}

HRESULT STDMETHODCALLTYPE SampleSinkFilter::SetSyncSource(IReferenceClock* pClock)
{
    SafeRelease(m_clock);
    m_clock = pClock;
    if (m_clock) m_clock->AddRef();
    return S_OK;
}

HRESULT STDMETHODCALLTYPE SampleSinkFilter::GetSyncSource(IReferenceClock** pClock)
{
    if (!pClock) return E_POINTER;
    *pClock = m_clock;
    if (*pClock) (*pClock)->AddRef();
    return S_OK;
}

HRESULT STDMETHODCALLTYPE SampleSinkFilter::EnumPins(IEnumPins** ppEnum)
{
    if (!ppEnum) return E_POINTER;
    *ppEnum = new SinkPinEnum(reinterpret_cast<IPin*>(m_pin), 0);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE SampleSinkFilter::FindPin(LPCWSTR Id, IPin** ppPin)
{
    if (!Id || !ppPin) return E_POINTER;
    if (wcscmp(Id, L"SinkIn") == 0 && m_pin)
    {
        *ppPin = reinterpret_cast<IPin*>(m_pin);
        (*ppPin)->AddRef();
        return S_OK;
    }
    *ppPin = nullptr;
    return VFW_E_NOT_FOUND;
}

HRESULT STDMETHODCALLTYPE SampleSinkFilter::QueryFilterInfo(FILTER_INFO* pInfo)
{
    if (!pInfo) return E_POINTER;
    pInfo->pGraph = m_graph;
    if (pInfo->pGraph) pInfo->pGraph->AddRef();
    wcscpy_s(pInfo->achName, m_name.empty() ? L"SinkFilter" : m_name.c_str());
    return S_OK;
}

HRESULT STDMETHODCALLTYPE SampleSinkFilter::JoinFilterGraph(IFilterGraph* pGraph, LPCWSTR pName)
{
    m_graph = pGraph;
    m_name = pName ? pName : L"SinkFilter";
    return S_OK;
}

static CbPixelFormat ToPixelFormat(uint32_t fourcc)
{
    switch (fourcc)
    {
    case 0x3231564E: // 'NV12'
        return CB_FMT_NV12;
    case 0x30323449: // 'I420'
        return CB_FMT_I420;
    case 0x32595559: // 'YUY2'
        return CB_FMT_YUY2;
    case 0x47504A4D: // 'MJPG'
        return CB_FMT_MJPG;
    case 0x34363248: // 'H264'
    case 0x61363268: // 'h264'
    case 0x31435641: // 'AVC1'
    case 0x63766131: // 'avc1'
    case 0x34363258: // 'X264'
    case 0x34363278: // 'x264'
        return CB_FMT_H264;
    case 0xE436EB7D: // MEDIASUBTYPE_RGB24.Data1
        return CB_FMT_RGB24;
    case 0xE436EB7E: // MEDIASUBTYPE_RGB32.Data1
        return CB_FMT_RGB32;
    default:
        return (fourcc != 0) ? CB_FMT_OTHER : CB_FMT_UNKNOWN;
    }
}

static GUID ResolvePreferredSubtype(const CbStartOptions& opt)
{
    if (opt.preferredFourcc != 0)
    {
        if (opt.preferredFourcc == 0x3231564E) return MEDIASUBTYPE_NV12;
        if (opt.preferredFourcc == 0x32595559) return MEDIASUBTYPE_YUY2;
        if (opt.preferredFourcc == 0x47504A4D) return MEDIASUBTYPE_MJPG;
        GUID g = MEDIASUBTYPE_NV12;
        g.Data1 = opt.preferredFourcc;
        return g;
    }

    switch (opt.preferredFormat)
    {
    case CB_FMT_NV12:  return MEDIASUBTYPE_NV12;
    case CB_FMT_I420:
    {
        GUID gI420 = MEDIASUBTYPE_NV12;
        gI420.Data1 = 0x30323449;
        return gI420;
    }
    case CB_FMT_YUY2:  return MEDIASUBTYPE_YUY2;
    case CB_FMT_MJPG:  return MEDIASUBTYPE_MJPG;
    case CB_FMT_H264:
    {
        GUID gH264 = MEDIASUBTYPE_NV12;
        gH264.Data1 = 0x34363248; // 'H264'
        return gH264;
    }
    case CB_FMT_RGB24: return MEDIASUBTYPE_RGB24;
    case CB_FMT_RGB32: return MEDIASUBTYPE_RGB32;
    default:           return GUID_NULL;
    }
}

static int ComputeStride(int width, uint32_t fourcc)
{
    if (width <= 0) return 0;
    switch (fourcc)
    {
    case 0x3231564E:
    case 0x30323449:
        return width;
    case 0x32595559:
        return width * 2;
    case 0xE436EB7D:
        return width * 3;
    case 0xE436EB7E:
        return width * 4;
    default:
        return 0;
    }
}

struct DeviceEntryInfo
{
    std::wstring friendlyName;
    std::wstring devicePath;
};

static bool EnumerateCategoryDevices(
    REFCLSID category,
    std::vector<DeviceEntryInfo>& outDevices,
    std::vector<IMoniker*>* outMonikers)
{
    outDevices.clear();
    if (outMonikers)
    {
        for (auto* m : *outMonikers) SafeRelease(m);
        outMonikers->clear();
    }

    ICreateDevEnum* devEnum = nullptr;
    IEnumMoniker* enumMoniker = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER,
        IID_ICreateDevEnum, reinterpret_cast<void**>(&devEnum));
    if (FAILED(hr) || !devEnum) return false;

    hr = devEnum->CreateClassEnumerator(category, &enumMoniker, 0);
    if (hr != S_OK || !enumMoniker)
    {
        SafeRelease(devEnum);
        return false;
    }

    IMoniker* moniker = nullptr;
    while (enumMoniker->Next(1, &moniker, nullptr) == S_OK)
    {
        DeviceEntryInfo entry;
        entry.friendlyName = L"(Unknown Device)";

        IPropertyBag* bag = nullptr;
        if (SUCCEEDED(moniker->BindToStorage(nullptr, nullptr, IID_IPropertyBag, reinterpret_cast<void**>(&bag))) && bag)
        {
            VARIANT var;
            VariantInit(&var);
            if (SUCCEEDED(bag->Read(L"FriendlyName", &var, nullptr)) && var.vt == VT_BSTR && var.bstrVal)
            {
                entry.friendlyName = var.bstrVal;
            }
            VariantClear(&var);

            VariantInit(&var);
            if (SUCCEEDED(bag->Read(L"DevicePath", &var, nullptr)) && var.vt == VT_BSTR && var.bstrVal)
            {
                entry.devicePath = var.bstrVal;
            }
            VariantClear(&var);

            SafeRelease(bag);
        }

        if (entry.devicePath.empty())
        {
            LPOLESTR dispName = nullptr;
            if (SUCCEEDED(moniker->GetDisplayName(nullptr, nullptr, &dispName)) && dispName)
            {
                entry.devicePath = dispName;
                CoTaskMemFree(dispName);
            }
        }

        outDevices.push_back(std::move(entry));
        if (outMonikers)
        {
            moniker->AddRef();
            outMonikers->push_back(moniker);
        }
        SafeRelease(moniker);
    }

    SafeRelease(enumMoniker);
    SafeRelease(devEnum);
    return true;
}

static bool EnumerateVideoMonikers(std::vector<std::wstring>& outNames, std::vector<IMoniker*>* outMonikers)
{
    outNames.clear();
    if (outMonikers)
    {
        for (auto* m : *outMonikers) SafeRelease(m);
        outMonikers->clear();
    }

    std::vector<DeviceEntryInfo> entries;
    if (!EnumerateCategoryDevices(CLSID_VideoInputDeviceCategory, entries, outMonikers))
    {
        return false;
    }

    outNames.reserve(entries.size());
    for (const auto& e : entries)
    {
        outNames.push_back(e.friendlyName);
    }
    return true;
}

/*
static bool CbApplyFpsToMediaType(AM_MEDIA_TYPE* pmt, double targetFps)
{
    if (pmt == nullptr || targetFps <= 0.0)
    {
        return false;
    }

    const REFERENCE_TIME frameInterval =
        static_cast<REFERENCE_TIME>(std::llround(10000000.0 / targetFps));

    if (pmt->formattype == FORMAT_VideoInfo &&
        pmt->cbFormat >= sizeof(VIDEOINFOHEADER) &&
        pmt->pbFormat != nullptr)
    {
        auto* vih = reinterpret_cast<VIDEOINFOHEADER*>(pmt->pbFormat);
        vih->AvgTimePerFrame = frameInterval;
        return true;
    }

    if (pmt->formattype == FORMAT_VideoInfo2 &&
        pmt->cbFormat >= sizeof(VIDEOINFOHEADER2) &&
        pmt->pbFormat != nullptr)
    {
        auto* vih2 = reinterpret_cast<VIDEOINFOHEADER2*>(pmt->pbFormat);
        vih2->AvgTimePerFrame = frameInterval;
        return true;
    }

    return false;
}
*/

static bool QueryDeviceFormats(int deviceIndex, std::vector<CbFormatInfo>& outList)
{
    outList.clear();
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    std::vector<std::wstring> names;
    std::vector<IMoniker*> monikers;
    bool ok = false;

    if (EnumerateVideoMonikers(names, &monikers) && deviceIndex >= 0 && deviceIndex < static_cast<int>(monikers.size()))
    {
        IBaseFilter* capFilter = nullptr;
        ICaptureGraphBuilder2* builder = nullptr;
        IPin* outPin = nullptr;
        IAMStreamConfig* pConfig = nullptr;

        if (SUCCEEDED(monikers[deviceIndex]->BindToObject(nullptr, nullptr, IID_IBaseFilter, reinterpret_cast<void**>(&capFilter))) && capFilter &&
            SUCCEEDED(CoCreateInstance(CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER, IID_ICaptureGraphBuilder2, reinterpret_cast<void**>(&builder))) && builder)
        {
            if (FAILED(builder->FindPin(capFilter, PINDIR_OUTPUT, &PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video, FALSE, 0, &outPin)))
            {
                builder->FindPin(capFilter, PINDIR_OUTPUT, nullptr, &MEDIATYPE_Video, FALSE, 0, &outPin);
            }

            if (outPin && SUCCEEDED(outPin->QueryInterface(IID_IAMStreamConfig, reinterpret_cast<void**>(&pConfig))) && pConfig)
            {
                int count = 0, capSize = 0;
                if (SUCCEEDED(pConfig->GetNumberOfCapabilities(&count, &capSize)) && count > 0)
                {
                    std::vector<BYTE> scc(static_cast<size_t>(capSize));
                    for (int i = 0; i < count; ++i)
                    {
                        AM_MEDIA_TYPE* pmt = nullptr;
                        if (FAILED(pConfig->GetStreamCaps(i, &pmt, scc.data())) || !pmt) continue;

                        int w = 0, h = 0;
                        double fps = 0.0;
                        bool parsed = false;

                        if (pmt->formattype == FORMAT_VideoInfo && pmt->pbFormat && pmt->cbFormat >= sizeof(VIDEOINFOHEADER))
                        {
                            auto* vih = reinterpret_cast<const VIDEOINFOHEADER*>(pmt->pbFormat);
                            w = vih->bmiHeader.biWidth;
                            h = std::abs(vih->bmiHeader.biHeight);
                            if (vih->AvgTimePerFrame > 0) fps = 10000000.0 / static_cast<double>(vih->AvgTimePerFrame);
                            parsed = true;
                        }
                        else if (pmt->formattype == FORMAT_VideoInfo2 && pmt->pbFormat && pmt->cbFormat >= sizeof(VIDEOINFOHEADER2))
                        {
                            auto* vih2 = reinterpret_cast<const VIDEOINFOHEADER2*>(pmt->pbFormat);
                            w = vih2->bmiHeader.biWidth;
                            h = std::abs(vih2->bmiHeader.biHeight);
                            if (vih2->AvgTimePerFrame > 0) fps = 10000000.0 / static_cast<double>(vih2->AvgTimePerFrame);
                            parsed = true;
                        }

                        if (parsed && w > 0 && h > 0)
                        {
                            const uint32_t fcc = pmt->subtype.Data1;
                            const auto px = ToPixelFormat(fcc);

                            double maxFps = fps;
                            if (scc.size() >= sizeof(VIDEO_STREAM_CONFIG_CAPS))
                            {
                                const auto* vscc = reinterpret_cast<const VIDEO_STREAM_CONFIG_CAPS*>(scc.data());
                                if (vscc->MinFrameInterval > 0)
                                {
                                    const double sccMaxFps = 10000000.0 / static_cast<double>(vscc->MinFrameInterval);
                                    if (sccMaxFps > maxFps)
                                    {
                                        maxFps = sccMaxFps;
                                    }
                                }
                            }

                            auto pushUniqueFormat = [&](double candidateFps)
                            {
                                if (candidateFps <= 0.0) return;

                                const double roundedFps = std::round(candidateFps * 100.0) / 100.0;
                                for (const auto& existing : outList)
                                {
                                    if (existing.width == w &&
                                        existing.height == h &&
                                        existing.subtypeFourcc == fcc &&
                                        std::fabs(existing.fps - roundedFps) < 0.25)
                                    {
                                        return;
                                    }
                                }

                                CbFormatInfo info{};
                                info.index = i;
                                info.width = w;
                                info.height = h;
                                info.fps = roundedFps;
                                info.subtypeFourcc = fcc;
                                info.pixelFormat = px;
                                outList.push_back(info);
                            };

                            pushUniqueFormat(fps);
                            if (maxFps > fps + 0.5)
                            {
                                pushUniqueFormat(maxFps);
                            }
                        }

                        FreeMediaTypeStruct(pmt);
                    }
                    ok = true;
                }
            }
        }

        SafeRelease(pConfig);
        SafeRelease(outPin);
        SafeRelease(builder);
        SafeRelease(capFilter);
    }

    for (auto* m : monikers) SafeRelease(m);
    if (SUCCEEDED(hrCo)) CoUninitialize();
    return ok;
}

static void ReleaseGraphHandles(
    IGraphBuilder*& graph,
    ICaptureGraphBuilder2*& builder,
    IMediaControl*& control,
    IBaseFilter*& capFilter,
    SampleSinkPin*& sinkPin,
    IPin*& capOutPin)
{
    if (control)
    {
        control->Stop();
    }
    if (graph)
    {
        IEnumFilters* pEnum = nullptr;
        if (SUCCEEDED(graph->EnumFilters(&pEnum)) && pEnum)
        {
            IBaseFilter* pFilter = nullptr;
            while (pEnum->Next(1, &pFilter, nullptr) == S_OK)
            {
                graph->RemoveFilter(pFilter);
                pEnum->Reset();
                SafeRelease(pFilter);
            }
            SafeRelease(pEnum);
        }
    }
    if (capOutPin) capOutPin->Disconnect();
    if (sinkPin) sinkPin->Disconnect();
    SafeRelease(sinkPin);
    SafeRelease(capOutPin);
    SafeRelease(capFilter);
    SafeRelease(control);
    SafeRelease(builder);
    SafeRelease(graph);
}

static void StopAndCleanupState()
{
    IGraphBuilder* graph = nullptr;
    ICaptureGraphBuilder2* builder = nullptr;
    IMediaControl* control = nullptr;
    IBaseFilter* capFilter = nullptr;
    SampleSinkPin* sinkPin = nullptr;
    IPin* capOutPin = nullptr;

    {
        std::lock_guard<std::mutex> lock(g_state.mtx);
        graph = g_state.graph;
        builder = g_state.builder;
        control = g_state.control;
        capFilter = g_state.capFilter;
        sinkPin = g_state.sinkPin;
        capOutPin = g_state.capOutPin;

        g_state.graph = nullptr;
        g_state.builder = nullptr;
        g_state.control = nullptr;
        g_state.capFilter = nullptr;
        g_state.sinkPin = nullptr;
        g_state.capOutPin = nullptr;
        g_state.width = 0;
        g_state.height = 0;
        g_state.subtypeFourcc = 0;
        g_state.latestFrame.clear();
        g_ringBuffer.Clear();
    }
    g_state.frameCount.store(0);
    g_state.lastTimestamp.store(0);

    ReleaseGraphHandles(graph, builder, control, capFilter, sinkPin, capOutPin);

    if (SUCCEEDED(g_lastCoInitHr))
    {
        CoUninitialize();
        g_lastCoInitHr = E_FAIL;
    }
}

static int TryStartOnce(const CbStartOptions& opt)
{
    IGraphBuilder* graph = nullptr;
    ICaptureGraphBuilder2* builder = nullptr;
    IMediaControl* control = nullptr;
    IBaseFilter* capFilter = nullptr;
    IPin* outPin = nullptr;
    SampleSinkPin* sinkPin = nullptr;
    SampleSinkFilter* sinkFilter = nullptr;

    std::vector<std::wstring> names;
    std::vector<IMoniker*> monikers;
    IMoniker* chosenMoniker = nullptr;
    DWORD exCode = 0;

    HRESULT hr = CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER,
        IID_IGraphBuilder, reinterpret_cast<void**>(&graph));
    if (FAILED(hr)) goto fail;

    hr = CoCreateInstance(CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER,
        IID_ICaptureGraphBuilder2, reinterpret_cast<void**>(&builder));
    if (FAILED(hr)) goto fail;

    hr = builder->SetFiltergraph(graph);
    if (FAILED(hr)) goto fail;

    if (!EnumerateVideoMonikers(names, &monikers) || monikers.empty())
    {
        hr = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        goto fail;
    }

    for (size_t i = 0; i < names.size(); ++i)
    {
        std::wprintf(L"[CaptureBridge] Dev[%zu]: %s\n", i, names[i].c_str());
        if (static_cast<int>(i) == opt.deviceIndex && !chosenMoniker)
        {
            chosenMoniker = monikers[i];
            chosenMoniker->AddRef();
            break;
        }
    }

    if (!chosenMoniker)
    {
        hr = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        goto fail;
    }

    hr = chosenMoniker->BindToObject(nullptr, nullptr, IID_IBaseFilter, reinterpret_cast<void**>(&capFilter));
    SafeRelease(chosenMoniker);
    for (auto* m : monikers) SafeRelease(m);
    monikers.clear();
    if (FAILED(hr) || !capFilter) goto fail;

    hr = graph->AddFilter(capFilter, L"CaptureFilter");
    if (FAILED(hr)) goto fail;

    hr = builder->FindPin(capFilter, PINDIR_OUTPUT, &PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video, FALSE, 0, &outPin);
    if (FAILED(hr) || !outPin)
    {
        hr = builder->FindPin(capFilter, PINDIR_OUTPUT, nullptr, &MEDIATYPE_Video, FALSE, 0, &outPin);
    }
    if (FAILED(hr) || !outPin) goto fail;

    std::printf("[CaptureBridge] Before ApplyBestMediaType\n");
    std::fflush(stdout);
    DumpPinCapabilities(outPin);
    ApplyBestMediaTypeEx(outPin, opt.width, opt.height, opt.targetFps, ResolvePreferredSubtype(opt));
    std::printf("[CaptureBridge] After ApplyBestMediaType\n");
    std::fflush(stdout);

    sinkFilter = new SampleSinkFilter();
    sinkPin = new SampleSinkPin(sinkFilter);
    sinkFilter->SetPin(sinkPin);
    graph->AddFilter(sinkFilter, L"SinkFilter");

    std::printf("[CaptureBridge] Before Connect\n");
    std::fflush(stdout);
    hr = outPin->Connect(sinkPin, nullptr);
    std::printf("[CaptureBridge] After Connect hr=0x%08lX\n", static_cast<unsigned long>(hr));
    std::fflush(stdout);
    if (FAILED(hr)) goto fail;

    hr = graph->QueryInterface(IID_IMediaControl, reinterpret_cast<void**>(&control));
    std::printf("[CaptureBridge] QueryInterface(IMediaControl) hr=0x%08lX\n", static_cast<unsigned long>(hr));
    std::fflush(stdout);
    if (FAILED(hr) || !control) goto fail;

    {
        std::lock_guard<std::mutex> lock(g_state.mtx);
        g_state.width = 0;
        g_state.height = 0;
        g_state.subtypeFourcc = 0;
        g_state.latestFrame.clear();
    }
    g_state.frameCount.store(0);
    g_state.lastTimestamp.store(0);

    std::printf("[CaptureBridge] Before Pause\n");
    std::fflush(stdout);
    exCode = 0;
    if (!InvokePause(control, &hr, &exCode) || FAILED(hr))
    {
        std::printf("[CaptureBridge] Pause failed hr=0x%08lX ex=0x%08lX\n",
            static_cast<unsigned long>(hr), static_cast<unsigned long>(exCode));
        goto fail;
    }

    {
        OAFilterState fs = State_Stopped;
        control->GetState(200, &fs);
    }

    std::printf("[CaptureBridge] Before Run\n");
    std::fflush(stdout);
    hr = control->Run();
    std::printf("[CaptureBridge] IMediaControl::Run() hr=0x%08lX\n", static_cast<unsigned long>(hr));
    std::fflush(stdout);
    if (FAILED(hr)) goto fail;

    {
        std::lock_guard<std::mutex> lock(g_state.mtx);
        g_state.graph = graph;
        g_state.builder = builder;
        g_state.control = control;
        g_state.capFilter = capFilter;
        g_state.sinkPin = sinkPin;
        g_state.capOutPin = outPin;
    }

    return 0;

fail:
    std::printf("[CaptureBridge] TryStartOnce failed hr=0x%08lX\n", static_cast<unsigned long>(hr));
    std::fflush(stdout);
    SafeRelease(chosenMoniker);
    for (auto* m : monikers) SafeRelease(m);
    ReleaseGraphHandles(graph, builder, control, capFilter, sinkPin, outPin);
    return static_cast<int>(hr);
}


static void StopAndCleanupSlot(CaptureSlot* slot)
{
    if (!slot) return;

    IGraphBuilder* graph = nullptr;
    ICaptureGraphBuilder2* builder = nullptr;
    IMediaControl* control = nullptr;
    IBaseFilter* capFilter = nullptr;
    SampleSinkPin* sinkPin = nullptr;
    IPin* capOutPin = nullptr;

    {
        std::lock_guard<std::mutex> lock(slot->state.mtx);
        graph = slot->state.graph;
        builder = slot->state.builder;
        control = slot->state.control;
        capFilter = slot->state.capFilter;
        sinkPin = slot->state.sinkPin;
        capOutPin = slot->state.capOutPin;

        slot->state.graph = nullptr;
        slot->state.builder = nullptr;
        slot->state.control = nullptr;
        slot->state.capFilter = nullptr;
        slot->state.sinkPin = nullptr;
        slot->state.capOutPin = nullptr;
        slot->state.width = 0;
        slot->state.height = 0;
        slot->state.subtypeFourcc = 0;
        slot->state.latestFrame.clear();
    }
    slot->ringBuffer.Clear();
    slot->state.frameCount.store(0);
    slot->state.lastTimestamp.store(0);

    ReleaseGraphHandles(graph, builder, control, capFilter, sinkPin, capOutPin);

    if (SUCCEEDED(slot->lastCoInitHr))
    {
        CoUninitialize();
        slot->lastCoInitHr = E_FAIL;
    }
}

static int TryStartSlotOnce(CaptureSlot* slot, const CbStartOptions& opt)
{
    if (!slot) return E_POINTER;

    IGraphBuilder* graph = nullptr;
    ICaptureGraphBuilder2* builder = nullptr;
    IMediaControl* control = nullptr;
    IBaseFilter* capFilter = nullptr;
    IPin* outPin = nullptr;
    SampleSinkPin* sinkPin = nullptr;
    SampleSinkFilter* sinkFilter = nullptr;

    std::vector<std::wstring> names;
    std::vector<IMoniker*> monikers;
    IMoniker* chosenMoniker = nullptr;
    DWORD exCode = 0;

    HRESULT hr = CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER,
        IID_IGraphBuilder, reinterpret_cast<void**>(&graph));
    if (FAILED(hr)) goto fail;

    hr = CoCreateInstance(CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER,
        IID_ICaptureGraphBuilder2, reinterpret_cast<void**>(&builder));
    if (FAILED(hr)) goto fail;

    hr = builder->SetFiltergraph(graph);
    if (FAILED(hr)) goto fail;

    if (!EnumerateVideoMonikers(names, &monikers) || monikers.empty())
    {
        hr = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        goto fail;
    }

    for (size_t i = 0; i < names.size(); ++i)
    {
        if (static_cast<int>(i) == opt.deviceIndex && !chosenMoniker)
        {
            chosenMoniker = monikers[i];
            chosenMoniker->AddRef();
            break;
        }
    }

    if (!chosenMoniker)
    {
        hr = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        goto fail;
    }

    hr = chosenMoniker->BindToObject(nullptr, nullptr, IID_IBaseFilter, reinterpret_cast<void**>(&capFilter));
    SafeRelease(chosenMoniker);
    for (auto* m : monikers) SafeRelease(m);
    monikers.clear();
    if (FAILED(hr) || !capFilter) goto fail;

    hr = graph->AddFilter(capFilter, L"CaptureFilter");
    if (FAILED(hr)) goto fail;

    hr = builder->FindPin(capFilter, PINDIR_OUTPUT, &PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video, FALSE, 0, &outPin);
    if (FAILED(hr) || !outPin)
    {
        hr = builder->FindPin(capFilter, PINDIR_OUTPUT, nullptr, &MEDIATYPE_Video, FALSE, 0, &outPin);
    }
    if (FAILED(hr) || !outPin) goto fail;

    DumpPinCapabilities(outPin);
    ApplyBestMediaTypeEx(outPin, opt.width, opt.height, opt.targetFps, ResolvePreferredSubtype(opt));

    sinkFilter = new SampleSinkFilter();
    sinkPin = new SampleSinkPin(sinkFilter, slot);
    sinkFilter->SetPin(sinkPin);
    graph->AddFilter(sinkFilter, L"SinkFilter");

    hr = outPin->Connect(sinkPin, nullptr);
    if (FAILED(hr)) goto fail;

    hr = graph->QueryInterface(IID_IMediaControl, reinterpret_cast<void**>(&control));
    if (FAILED(hr) || !control) goto fail;

    {
        std::lock_guard<std::mutex> lock(slot->state.mtx);
        slot->state.width = 0;
        slot->state.height = 0;
        slot->state.subtypeFourcc = 0;
        slot->state.latestFrame.clear();
    }
    slot->state.frameCount.store(0);
    slot->state.lastTimestamp.store(0);

    exCode = 0;
    if (!InvokePause(control, &hr, &exCode) || FAILED(hr))
    {
        goto fail;
    }

    {
        OAFilterState fs = State_Stopped;
        control->GetState(200, &fs);
    }

    hr = control->Run();
    if (FAILED(hr)) goto fail;

    {
        std::lock_guard<std::mutex> lock(slot->state.mtx);
        slot->state.graph = graph;
        slot->state.builder = builder;
        slot->state.control = control;
        slot->state.capFilter = capFilter;
        slot->state.sinkPin = sinkPin;
        slot->state.capOutPin = outPin;
    }

    return 0;

fail:
    SafeRelease(chosenMoniker);
    for (auto* m : monikers) SafeRelease(m);
    ReleaseGraphHandles(graph, builder, control, capFilter, sinkPin, outPin);
    return static_cast<int>(hr);
}



// ============================================================================
// Media Foundation H.264 (QSV 優先 & 品質固定) MP4 エンコーダ実装
// ============================================================================

struct AudioWaveSpec
{
    uint32_t samplesPerSec = kDefaultAudioSampleRate;
    uint16_t channels = kDefaultAudioChannels;
    uint16_t bitsPerSample = kDefaultAudioBits;
    bool isFloat = false;
};

class AudioSinkPin;

class AudioSinkFilter final : public IBaseFilter
{
public:
    AudioSinkFilter() : m_ref(1), m_state(State_Stopped), m_clock(nullptr), m_graph(nullptr), m_pin(nullptr) {}
    ~AudioSinkFilter() { SafeRelease(m_clock); }

    void SetPin(AudioSinkPin* pin) { m_pin = pin; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IPersist || riid == IID_IMediaFilter || riid == IID_IBaseFilter)
        {
            *ppv = static_cast<IBaseFilter*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return m_ref.fetch_add(1, std::memory_order_acq_rel) + 1; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG prev = m_ref.fetch_sub(1, std::memory_order_acq_rel);
        ULONG next = prev - 1;
        if (next == 0) delete this;
        return next;
    }
    HRESULT STDMETHODCALLTYPE GetClassID(CLSID* pClassID) override
    {
        if (!pClassID) return E_POINTER;
        *pClassID = GUID_NULL;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Stop() override { m_state = State_Stopped; return S_OK; }
    HRESULT STDMETHODCALLTYPE Pause() override { m_state = State_Paused; return S_OK; }
    HRESULT STDMETHODCALLTYPE Run(REFERENCE_TIME) override { m_state = State_Running; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetState(DWORD, FILTER_STATE* State) override
    {
        if (!State) return E_POINTER;
        *State = m_state;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetSyncSource(IReferenceClock* pClock) override
    {
        SafeRelease(m_clock);
        m_clock = pClock;
        if (m_clock) m_clock->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSyncSource(IReferenceClock** pClock) override
    {
        if (!pClock) return E_POINTER;
        *pClock = m_clock;
        if (*pClock) (*pClock)->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE EnumPins(IEnumPins** ppEnum) override;
    HRESULT STDMETHODCALLTYPE FindPin(LPCWSTR Id, IPin** ppPin) override;
    HRESULT STDMETHODCALLTYPE QueryFilterInfo(FILTER_INFO* pInfo) override
    {
        if (!pInfo) return E_POINTER;
        pInfo->pGraph = m_graph;
        if (pInfo->pGraph) pInfo->pGraph->AddRef();
        wcscpy_s(pInfo->achName, m_name.empty() ? L"AudioSinkFilter" : m_name.c_str());
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE JoinFilterGraph(IFilterGraph* pGraph, LPCWSTR pName) override
    {
        m_graph = pGraph;
        m_name = pName ? pName : L"AudioSinkFilter";
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE QueryVendorInfo(LPWSTR* pVendorInfo) override
    {
        if (!pVendorInfo) return E_POINTER;
        *pVendorInfo = nullptr;
        return E_NOTIMPL;
    }

private:
    std::atomic<ULONG> m_ref;
    FILTER_STATE m_state;
    IReferenceClock* m_clock;
    IFilterGraph* m_graph;
    AudioSinkPin* m_pin;
    std::wstring m_name;
};

class AudioSinkPin final : public IPin, public IMemInputPin
{
public:
    explicit AudioSinkPin(AudioSinkFilter* filter) : m_ref(1), m_filter(filter)
    {
        if (m_filter) m_filter->AddRef();
        m_alloc = new SimpleAllocator();
    }
    ~AudioSinkPin()
    {
        ClearMt();
        SafeRelease(m_connected);
        SafeRelease(m_alloc);
        SafeRelease(m_filter);
    }

    void SetPcmCallback(void* userCtx, void (*onPcm)(void* userCtx, const uint8_t* data, size_t bytes, const AudioWaveSpec& spec))
    {
        std::lock_guard<std::mutex> lock(m_cbMtx);
        m_userCtx = userCtx;
        m_onPcm = onPcm;
    }

    void ClearMt()
    {
        if (m_hasMt && m_mt.cbFormat && m_mt.pbFormat)
        {
            CoTaskMemFree(m_mt.pbFormat);
            m_mt.pbFormat = nullptr;
            m_mt.cbFormat = 0;
        }
        m_hasMt = false;
    }

    void ParseWaveFormat(const AM_MEDIA_TYPE* pmt)
    {
        if (!pmt || pmt->formattype != FORMAT_WaveFormatEx || !pmt->pbFormat || pmt->cbFormat < sizeof(WAVEFORMATEX))
            return;

        const auto* wfx = reinterpret_cast<const WAVEFORMATEX*>(pmt->pbFormat);
        std::lock_guard<std::mutex> lock(m_cbMtx);
        m_spec.samplesPerSec = wfx->nSamplesPerSec > 0 ? wfx->nSamplesPerSec : 48000;
        m_spec.channels = wfx->nChannels > 0 ? wfx->nChannels : 2;
        m_spec.bitsPerSample = wfx->wBitsPerSample > 0 ? wfx->wBitsPerSample : 16;
        m_spec.isFloat = (wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);

        if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && pmt->cbFormat >= sizeof(WAVEFORMATEXTENSIBLE))
        {
            const auto* wfex = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(pmt->pbFormat);
            if (wfex->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)
            {
                m_spec.isFloat = true;
            }
            else if (wfex->SubFormat == KSDATAFORMAT_SUBTYPE_PCM)
            {
                m_spec.isFloat = false;
            }
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IPin) { *ppv = static_cast<IPin*>(this); AddRef(); return S_OK; }
        if (riid == IID_IMemInputPin) { *ppv = static_cast<IMemInputPin*>(this); AddRef(); return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return m_ref.fetch_add(1, std::memory_order_acq_rel) + 1; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG prev = m_ref.fetch_sub(1, std::memory_order_acq_rel);
        ULONG next = prev - 1;
        if (next == 0) delete this;
        return next;
    }

    HRESULT STDMETHODCALLTYPE Connect(IPin* pReceivePin, const AM_MEDIA_TYPE* pmt) override
    {
        if (!pReceivePin) return E_POINTER;
        if (pmt && QueryAccept(pmt) != S_OK) return VFW_E_TYPE_NOT_ACCEPTED;
        SafeRelease(m_connected);
        m_connected = pReceivePin;
        m_connected->AddRef();
        if (pmt)
        {
            ClearMt();
            m_mt = *pmt;
            m_mt.pUnk = nullptr;
            if (pmt->cbFormat > 0 && pmt->pbFormat)
            {
                m_mt.pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(pmt->cbFormat));
                if (m_mt.pbFormat) std::memcpy(m_mt.pbFormat, pmt->pbFormat, pmt->cbFormat);
            }
            m_hasMt = true;
            ParseWaveFormat(&m_mt);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ReceiveConnection(IPin* pConnector, const AM_MEDIA_TYPE* pmt) override
    {
        return Connect(pConnector, pmt);
    }
    HRESULT STDMETHODCALLTYPE Disconnect() override { ClearMt(); SafeRelease(m_connected); return S_OK; }
    HRESULT STDMETHODCALLTYPE ConnectedTo(IPin** pPin) override
    {
        if (!pPin) return E_POINTER;
        if (!m_connected) return VFW_E_NOT_CONNECTED;
        *pPin = m_connected; (*pPin)->AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ConnectionMediaType(AM_MEDIA_TYPE* pmt) override
    {
        if (!pmt) return E_POINTER;
        if (!m_connected || !m_hasMt) return VFW_E_NOT_CONNECTED;
        *pmt = m_mt; pmt->pUnk = nullptr;
        if (m_mt.cbFormat > 0 && m_mt.pbFormat)
        {
            pmt->pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(m_mt.cbFormat));
            if (pmt->pbFormat) std::memcpy(pmt->pbFormat, m_mt.pbFormat, m_mt.cbFormat);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE QueryPinInfo(PIN_INFO* pInfo) override
    {
        if (!pInfo) return E_POINTER;
        pInfo->pFilter = m_filter; if (pInfo->pFilter) pInfo->pFilter->AddRef();
        pInfo->dir = PINDIR_INPUT;
        wcscpy_s(pInfo->achName, L"AudioIn");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE QueryDirection(PIN_DIRECTION* pPinDir) override
    {
        if (!pPinDir) return E_POINTER;
        *pPinDir = PINDIR_INPUT; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE QueryId(LPWSTR* Id) override
    {
        if (!Id) return E_POINTER;
        *Id = static_cast<LPWSTR>(CoTaskMemAlloc(sizeof(L"AudioIn")));
        if (!*Id) return E_OUTOFMEMORY;
        wcscpy_s(*Id, _countof(L"AudioIn"), L"AudioIn");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE QueryAccept(const AM_MEDIA_TYPE* pmt) override
    {
        if (!pmt) return E_POINTER;
        if (pmt->majortype != MEDIATYPE_Audio) return S_FALSE;
        ParseWaveFormat(pmt);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE EnumMediaTypes(IEnumMediaTypes** ppEnum) override
    {
        if (!ppEnum) return E_POINTER;
        *ppEnum = nullptr; return VFW_E_NO_ACCEPTABLE_TYPES;
    }
    HRESULT STDMETHODCALLTYPE QueryInternalConnections(IPin**, ULONG*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EndOfStream() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE BeginFlush() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE EndFlush() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE GetAllocator(IMemAllocator** ppAllocator) override
    {
        if (!ppAllocator) return E_POINTER;
        *ppAllocator = m_alloc; m_alloc->AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE NotifyAllocator(IMemAllocator* pAllocator, BOOL) override
    {
        if (!pAllocator) return E_POINTER;
        SafeRelease(m_alloc); m_alloc = pAllocator; m_alloc->AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetAllocatorRequirements(ALLOCATOR_PROPERTIES* pProps) override
    {
        if (!pProps) return E_POINTER;
        pProps->cBuffers = 8;
        pProps->cbBuffer = 48000 * 4 * 2;
        pProps->cbAlign = 1;
        pProps->cbPrefix = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Receive(IMediaSample* pSample) override
    {
        if (!pSample) return E_POINTER;
        BYTE* pData = nullptr;
        HRESULT hr = pSample->GetPointer(&pData);
        long len = pSample->GetActualDataLength();
        if (FAILED(hr) || !pData || len <= 0) return S_OK;

        std::lock_guard<std::mutex> lock(m_cbMtx);
        if (m_onPcm)
        {
            m_onPcm(m_userCtx, pData, static_cast<size_t>(len), m_spec);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ReceiveMultiple(IMediaSample** pSamples, long nSamples, long* nSamplesProcessed) override
    {
        if (!pSamples || !nSamplesProcessed) return E_POINTER;
        long done = 0;
        for (long i = 0; i < nSamples; i++)
        {
            if (FAILED(Receive(pSamples[i]))) break;
            done++;
        }
        *nSamplesProcessed = done;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ReceiveCanBlock() override { return S_OK; }

private:
    std::atomic<ULONG> m_ref;
    IPin* m_connected = nullptr;
    IMemAllocator* m_alloc = nullptr;
    AM_MEDIA_TYPE m_mt{};
    bool m_hasMt = false;
    AudioSinkFilter* m_filter = nullptr;
    AudioWaveSpec m_spec{};
    std::mutex m_cbMtx;
    void* m_userCtx = nullptr;
    void (*m_onPcm)(void*, const uint8_t*, size_t, const AudioWaveSpec&) = nullptr;
};

inline HRESULT STDMETHODCALLTYPE AudioSinkFilter::EnumPins(IEnumPins** ppEnum)
{
    if (!ppEnum) return E_POINTER;
    *ppEnum = new SinkPinEnum(reinterpret_cast<IPin*>(m_pin), 0);
    return S_OK;
}

inline HRESULT STDMETHODCALLTYPE AudioSinkFilter::FindPin(LPCWSTR Id, IPin** ppPin)
{
    if (!Id || !ppPin) return E_POINTER;
    if (wcscmp(Id, L"AudioIn") == 0 && m_pin)
    {
        *ppPin = reinterpret_cast<IPin*>(m_pin);
        (*ppPin)->AddRef();
        return S_OK;
    }
    *ppPin = nullptr;
    return VFW_E_NOT_FOUND;
}

static void AppendNormalizedPcm48kStereo16(
    const uint8_t* src,
    size_t srcBytes,
    const AudioWaveSpec& spec,
    std::vector<int16_t>& dstSamples)
{
    const uint16_t ch = (spec.channels > 0) ? spec.channels : 1;
    const uint16_t bps = (spec.bitsPerSample > 0) ? spec.bitsPerSample : 16;
    const uint32_t frameBytes = ch * (bps / 8);
    if (frameBytes == 0 || srcBytes < frameBytes) return;

    const size_t srcFrames = srcBytes / frameBytes;
    const double srcRate = (spec.samplesPerSec > 0) ? static_cast<double>(spec.samplesPerSec) : 48000.0;
    const double ratio = 48000.0 / srcRate;
    const size_t outFrames = std::max<size_t>(1, static_cast<size_t>(std::llround(srcFrames * ratio)));

    auto readChannelSample = [&](size_t frameIdx, uint16_t channelIdx) -> float {
        const size_t offset = frameIdx * frameBytes + channelIdx * (bps / 8);
        if (spec.isFloat && bps == 32)
        {
            float f = 0.0f;
            std::memcpy(&f, src + offset, sizeof(float));
            return std::clamp(f, -1.0f, 1.0f);
        }
        if (bps == 16)
        {
            int16_t s = 0;
            std::memcpy(&s, src + offset, sizeof(int16_t));
            return static_cast<float>(s) / 32768.0f;
        }
        if (bps == 8)
        {
            uint8_t u = src[offset];
            return (static_cast<float>(u) - 128.0f) / 128.0f;
        }
        if (bps == 24)
        {
            int32_t v = (static_cast<int32_t>(src[offset + 0])) |
                        (static_cast<int32_t>(src[offset + 1]) << 8) |
                        (static_cast<int32_t>(static_cast<int8_t>(src[offset + 2])) << 16);
            return static_cast<float>(v) / 8388608.0f;
        }
        if (bps == 32)
        {
            int32_t v = 0;
            std::memcpy(&v, src + offset, sizeof(int32_t));
            return static_cast<float>(v) / 2147483648.0f;
        }
        return 0.0f;
    };

    dstSamples.reserve(dstSamples.size() + outFrames * 2);

    for (size_t i = 0; i < outFrames; ++i)
    {
        double srcPos = static_cast<double>(i) / ratio;
        size_t idx0 = std::min<size_t>(srcFrames - 1, static_cast<size_t>(srcPos));
        size_t idx1 = std::min<size_t>(srcFrames - 1, idx0 + 1);
        float frac = static_cast<float>(srcPos - static_cast<double>(idx0));

        float l0 = readChannelSample(idx0, 0);
        float l1 = readChannelSample(idx1, 0);
        float l = l0 + (l1 - l0) * frac;

        float r;
        if (ch >= 2)
        {
            float r0 = readChannelSample(idx0, 1);
            float r1 = readChannelSample(idx1, 1);
            r = r0 + (r1 - r0) * frac;
        }
        else
        {
            r = l;
        }

        int16_t sL = static_cast<int16_t>(std::lrint(std::clamp(l, -1.0f, 1.0f) * 32767.0f));
        int16_t sR = static_cast<int16_t>(std::lrint(std::clamp(r, -1.0f, 1.0f) * 32767.0f));
        dstSamples.push_back(sL);
        dstSamples.push_back(sR);
    }
}

struct MfMp4EncoderContext
{
    std::mutex mtx;
    bool mfStarted = false;
    bool writingStarted = false;
    int width = 0;
    int height = 0;
    DWORD videoStreamIndex = 0;
    DWORD audioStreamIndex = MF_SINK_WRITER_INVALID_STREAM_INDEX;
    bool hasAudioStream = false;

    int32_t audioDeviceIndex = -1;
    std::vector<uint8_t> nv12Buffer;
    std::wstring encoderName = L"SinkWriter Auto";

    // 共通基準クロック（100ns単位）
    LARGE_INTEGER qpcFreq{};
    LARGE_INTEGER recordStartQpc{};
    bool hasRecordStartQpc = false;
    int64_t lastVideoPts100ns = 0;
    bool hasVideoPts = false;

    // 音声 PCM バッファ（48000 Hz / 2ch / 16bit）
    std::mutex audioMtx;
    std::vector<int16_t> pcmQueue;
    uint64_t emittedAudioSamplesPerCh = 0;

    // 音声 DirectShow グラフ
    IGraphBuilder* audioGraph = nullptr;
    ICaptureGraphBuilder2* audioBuilder = nullptr;
    IMediaControl* audioControl = nullptr;
    IBaseFilter* audioCapFilter = nullptr;
    IPin* audioOutPin = nullptr;
    AudioSinkPin* audioSinkPin = nullptr;
    AudioSinkFilter* audioSinkFilter = nullptr;

    std::atomic<bool> acceptAudioPcm{false};
    int64_t audioStartQpc = 0;
    bool hasAudioStartQpc = false;

    bool audioGraphPrestarted = false;
    bool hasLoggedFirstAudioPcm = false;

    bool hasFirstVideoFrameWritten = false;
    LARGE_INTEGER lastSyncLogQpc{};
    uint64_t lastLoggedBucket = 0;
    int32_t audioSampleRate = static_cast<int32_t>(kDefaultAudioSampleRate);
    int32_t audioChannels = static_cast<int32_t>(kDefaultAudioChannels);
    int32_t audioBitrateBps = static_cast<int32_t>(kAudioBitrateBps);

    ComPtr<IMFSinkWriter> sinkWriter;
    ComPtr<IMFTransform> encoderTransform;

    ComPtr<ID3D11Device> d3dDevice;
    ComPtr<ID3D11DeviceContext> d3dContext;
    ComPtr<IMFDXGIDeviceManager> dxgiDeviceManager;
    UINT dxgiResetToken = 0;

    int32_t encoderEngine = CB_ENCODER_AUTO;
    int32_t activeSlotIndex = -1;

    int32_t videoFpsNum = 60000;
    int32_t videoFpsDen = 1001;

    // 調査用カウンタ
    uint64_t audioOverflowDrops = 0;
    uint64_t audioLeadTrimFrames = 0;
    uint64_t audioChunksWritten = 0;
    uint32_t dupStreak = 0;
    uint32_t maxDupStreak = 0;
    uint64_t dupBurstEvents = 0;

    // 先行起動・実測オフセット（100ns / QPC）
    bool audioGraphReadyForReuse = false;
    LARGE_INTEGER audioPrestartQpc{};
    bool hasAudioPrestartQpc = false;
    LARGE_INTEGER firstAudioPcmQpc{};
    bool hasFirstAudioPcmQpc = false;
    int64_t measuredAudioLead100ns = 0;
    uint64_t pendingSilencePadFrames = 0;
    bool decidedInitialAudioPad = false;
};

struct ScopedComInit
{
    HRESULT hr = E_FAIL;
    bool shouldUninit = false;

    ScopedComInit()
    {
        hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        shouldUninit = SUCCEEDED(hr);
    }

    ~ScopedComInit()
    {
        if (shouldUninit)
        {
            CoUninitialize();
        }
    }
};


// 切り戻し用の互換エイリアス（不要になったらこの1行を消す）
using MfEncoderContext = MfMp4EncoderContext;

static void StopAndReleaseAudioGraph(MfMp4EncoderContext* ctx); // 追加
static bool StartAudioCaptureGraph(MfMp4EncoderContext* ctx, int32_t audioDeviceIndex); // 追加


static HRESULT PrestartAudioGraphForSlot(MfEncoderContext* ctx)
{
    if (!ctx) return E_POINTER;

    char buf[256];
    if (ctx->audioDeviceIndex < 0)
    {
        std::snprintf(buf, sizeof(buf), "[SYNC] stage=prestart_skip reason=no_audio_dev slot=%d\n", ctx->activeSlotIndex);
        OutputDebugStringA(buf);
        return S_FALSE;
    }

    if (ctx->audioGraphPrestarted || ctx->audioControl != nullptr)
    {
        std::snprintf(buf, sizeof(buf), "[SYNC] stage=prestart_skip reason=already_started audioIdx=%d\n", ctx->audioDeviceIndex);
        OutputDebugStringA(buf);
        return S_OK;
    }

    ScopedComInit comInit;
    ctx->acceptAudioPcm.store(true, std::memory_order_release);
    if (!StartAudioCaptureGraph(ctx, ctx->audioDeviceIndex))
    {
        ctx->acceptAudioPcm.store(false, std::memory_order_release);
        StopAndReleaseAudioGraph(ctx);
        std::snprintf(buf, sizeof(buf), "[SYNC] stage=prestart_fail audioIdx=%d\n", ctx->audioDeviceIndex);
        OutputDebugStringA(buf);
        return E_FAIL;
    }

    QueryPerformanceCounter(&ctx->audioPrestartQpc);
    ctx->hasAudioPrestartQpc = true;
    ctx->audioGraphReadyForReuse = true;
    ctx->hasAudioStream = true;
    ctx->audioGraphPrestarted = true;

    std::snprintf(buf, sizeof(buf), "[SYNC] stage=prestart_ok audioIdx=%d slot=%d\n", ctx->audioDeviceIndex, ctx->activeSlotIndex);
    OutputDebugStringA(buf);
    return S_OK;
}

static int64_t ElapsedHundredNsSinceStart(MfMp4EncoderContext* ctx)
{
    if (!ctx || !ctx->hasRecordStartQpc || ctx->qpcFreq.QuadPart <= 0) return 0;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const double elapsedSec = static_cast<double>(now.QuadPart - ctx->recordStartQpc.QuadPart) /
                               static_cast<double>(ctx->qpcFreq.QuadPart);
    if (elapsedSec <= 0.0) return 0;
    return static_cast<int64_t>(std::llround(elapsedSec * 10'000'000.0));
}

static void AppendNormalizedPcm16(
    const uint8_t* src,
    size_t srcBytes,
    const AudioWaveSpec& spec,
    uint32_t targetSampleRate,
    uint32_t targetChannels,
    std::vector<int16_t>& dstSamples)
{
    const uint16_t srcCh = (spec.channels > 0) ? spec.channels : 1;
    const uint16_t bps = (spec.bitsPerSample > 0) ? spec.bitsPerSample : 16;
    const uint32_t bytesPerSample = std::max<uint32_t>(1, bps / 8U);
    const uint32_t frameBytes = srcCh * bytesPerSample;
    if (!src || srcBytes < frameBytes) return;

    const uint32_t dstRate = (targetSampleRate > 0) ? targetSampleRate : kDefaultAudioSampleRate;
    const uint32_t dstCh = std::clamp<uint32_t>(
        (targetChannels > 0) ? targetChannels : kDefaultAudioChannels, 1U, 2U);

    const size_t srcFrames = srcBytes / frameBytes;
    const double srcRate = (spec.samplesPerSec > 0) ? static_cast<double>(spec.samplesPerSec) : static_cast<double>(dstRate);
    const double ratio = static_cast<double>(dstRate) / srcRate;
    const size_t outFrames = std::max<size_t>(1, static_cast<size_t>(std::llround(srcFrames * ratio)));

    auto readChannelSample = [&](size_t frameIdx, uint16_t channelIdx) -> float {
        const uint16_t chIdx = (channelIdx < srcCh) ? channelIdx : 0;
        const size_t offset = frameIdx * frameBytes + static_cast<size_t>(chIdx) * bytesPerSample;
        if (spec.isFloat && bps == 32)
        {
            float f = 0.0f;
            std::memcpy(&f, src + offset, sizeof(float));
            return std::clamp(f, -1.0f, 1.0f);
        }
        if (bps == 16)
        {
            int16_t s = 0;
            std::memcpy(&s, src + offset, sizeof(int16_t));
            return static_cast<float>(s) / 32768.0f;
        }
        if (bps == 8)
        {
            uint8_t u = src[offset];
            return (static_cast<float>(u) - 128.0f) / 128.0f;
        }
        if (bps == 24)
        {
            int32_t v = (static_cast<int32_t>(src[offset + 0])) |
                        (static_cast<int32_t>(src[offset + 1]) << 8) |
                        (static_cast<int32_t>(static_cast<int8_t>(src[offset + 2])) << 16);
            return static_cast<float>(v) / 8388608.0f;
        }
        if (bps == 32)
        {
            int32_t v = 0;
            std::memcpy(&v, src + offset, sizeof(int32_t));
            return static_cast<float>(v) / 2147483648.0f;
        }
        return 0.0f;
    };

    dstSamples.reserve(dstSamples.size() + outFrames * static_cast<size_t>(dstCh));

    for (size_t i = 0; i < outFrames; ++i)
    {
        const double srcPos = static_cast<double>(i) / ratio;
        const size_t idx0 = std::min<size_t>(srcFrames - 1, static_cast<size_t>(srcPos));
        const size_t idx1 = std::min<size_t>(srcFrames - 1, idx0 + 1);
        const float frac = static_cast<float>(srcPos - static_cast<double>(idx0));

        const float l0 = readChannelSample(idx0, 0);
        const float l1 = readChannelSample(idx1, 0);
        const float l = l0 + (l1 - l0) * frac;

        if (dstCh == 1)
        {
            float m = l;
            if (srcCh >= 2)
            {
                const float r0 = readChannelSample(idx0, 1);
                const float r1 = readChannelSample(idx1, 1);
                const float r = r0 + (r1 - r0) * frac;
                m = 0.5f * (l + r);
            }
            const int16_t sM = static_cast<int16_t>(std::lrint(std::clamp(m, -1.0f, 1.0f) * 32767.0f));
            dstSamples.push_back(sM);
        }
        else
        {
            float r;
            if (srcCh >= 2)
            {
                const float r0 = readChannelSample(idx0, 1);
                const float r1 = readChannelSample(idx1, 1);
                r = r0 + (r1 - r0) * frac;
            }
            else
            {
                r = l;
            }

            const int16_t sL = static_cast<int16_t>(std::lrint(std::clamp(l, -1.0f, 1.0f) * 32767.0f));
            const int16_t sR = static_cast<int16_t>(std::lrint(std::clamp(r, -1.0f, 1.0f) * 32767.0f));
            dstSamples.push_back(sL);
            dstSamples.push_back(sR);
        }
    }
}

static void OnCapturedAudioPcm(void* userCtx, const uint8_t* data, size_t bytes, const AudioWaveSpec& spec)
{
    auto* ctx = static_cast<MfMp4EncoderContext*>(userCtx);
    if (!ctx || !data || bytes == 0) return;
    if (!ctx->acceptAudioPcm.load(std::memory_order_acquire)) return;

    const uint32_t targetRate = (ctx->audioSampleRate > 0)
        ? static_cast<uint32_t>(ctx->audioSampleRate)
        : kDefaultAudioSampleRate;
    const uint32_t targetChannels = std::clamp<uint32_t>(
        (ctx->audioChannels > 0) ? static_cast<uint32_t>(ctx->audioChannels) : kDefaultAudioChannels,
        1U, 2U);

    std::vector<int16_t> converted;
    AppendNormalizedPcm16(data, bytes, spec, targetRate, targetChannels, converted);
    if (converted.empty()) return;

    std::lock_guard<std::mutex> lock(ctx->audioMtx);
    if (!ctx->hasFirstAudioPcmQpc)
    {
        QueryPerformanceCounter(&ctx->firstAudioPcmQpc);
        ctx->hasFirstAudioPcmQpc = true;
    }

    if (!ctx->hasLoggedFirstAudioPcm && ctx->hasRecordStartQpc && ctx->qpcFreq.QuadPart > 0)
    {
        ctx->hasLoggedFirstAudioPcm = true;
        const double firstAudioDelayMs =
            static_cast<double>(ElapsedHundredNsSinceStart(ctx)) / 10000.0;
        char audFirstBuf[256];
        std::snprintf(audFirstBuf, sizeof(audFirstBuf),
            "[SYNC] stage=first_audio delayMs=%.1f prestarted=%d src=%uHz/%uch/%ubit (%s) bytes=%zu\n",
            firstAudioDelayMs,
            ctx->audioGraphPrestarted ? 1 : 0,
            spec.samplesPerSec,
            spec.channels,
            spec.bitsPerSample,
            spec.isFloat ? "float" : "int",
            bytes);
        OutputDebugStringA(audFirstBuf);
    }

    const size_t maxQueuedSamples = static_cast<size_t>(targetRate) * static_cast<size_t>(targetChannels) * 2U;
    if (ctx->pcmQueue.size() + converted.size() > maxQueuedSamples)
    {
        const size_t overflow = (ctx->pcmQueue.size() + converted.size()) - maxQueuedSamples;
        const size_t ch = static_cast<size_t>(targetChannels);
        const size_t dropSamples = std::min(ctx->pcmQueue.size(), ((overflow + ch - 1U) / ch) * ch);
        ctx->pcmQueue.erase(ctx->pcmQueue.begin(), ctx->pcmQueue.begin() + dropSamples);
        ctx->audioOverflowDrops++;
    }
    ctx->pcmQueue.insert(ctx->pcmQueue.end(), converted.begin(), converted.end());
}


static void StopAndReleaseAudioGraph(MfMp4EncoderContext* ctx)
{
    if (!ctx) return;
    if (ctx->audioSinkPin)
    {
        ctx->audioSinkPin->SetPcmCallback(nullptr, nullptr);
    }
    if (ctx->audioControl)
    {
        ctx->audioControl->Stop();
    }
    if (ctx->audioGraph)
    {
        IEnumFilters* pEnum = nullptr;
        if (SUCCEEDED(ctx->audioGraph->EnumFilters(&pEnum)) && pEnum)
        {
            IBaseFilter* pFilter = nullptr;
            while (pEnum->Next(1, &pFilter, nullptr) == S_OK)
            {
                ctx->audioGraph->RemoveFilter(pFilter);
                pEnum->Reset();
                SafeRelease(pFilter);
            }
            SafeRelease(pEnum);
        }
    }
    if (ctx->audioOutPin) ctx->audioOutPin->Disconnect();
    if (ctx->audioSinkPin) ctx->audioSinkPin->Disconnect();

    SafeRelease(ctx->audioSinkPin);
    SafeRelease(ctx->audioSinkFilter);
    SafeRelease(ctx->audioOutPin);
    SafeRelease(ctx->audioCapFilter);
    SafeRelease(ctx->audioControl);
    SafeRelease(ctx->audioBuilder);
    SafeRelease(ctx->audioGraph);

    ctx->audioGraphPrestarted = false;
    ctx->audioGraphReadyForReuse = false;
    ctx->hasAudioPrestartQpc = false;
    ctx->hasFirstAudioPcmQpc = false;
}

static void ComputeInitialSilencePadding(MfMp4EncoderContext* ctx)
{
    constexpr int64_t kMaxSilencePad100ns = 1000LL * 10'000LL; // 必要なら上限を緩和（例: 1000ms）
    if (!ctx || ctx->decidedInitialAudioPad || !ctx->hasRecordStartQpc || ctx->qpcFreq.QuadPart <= 0)
        return;

    ctx->decidedInitialAudioPad = true;
    int64_t pad100ns = 0;

    if (ctx->hasFirstAudioPcmQpc)
    {
        const int64_t diff100ns = static_cast<int64_t>(
            std::llround(static_cast<double>(ctx->firstAudioPcmQpc.QuadPart - ctx->recordStartQpc.QuadPart) *
                         10'000'000.0 / static_cast<double>(ctx->qpcFreq.QuadPart)));
        if (diff100ns > 0)
        {
            pad100ns = std::min(diff100ns, kMaxSilencePad100ns);
        }
    }
    else if (!ctx->audioGraphPrestarted)
    {
        pad100ns = 60LL * 10'000LL;
    }

    const uint32_t sampleRate = (ctx->audioSampleRate > 0)
        ? static_cast<uint32_t>(ctx->audioSampleRate)
        : kDefaultAudioSampleRate;
    ctx->measuredAudioLead100ns = pad100ns;
    ctx->pendingSilencePadFrames = static_cast<uint64_t>((pad100ns * sampleRate) / 10'000'000LL);
}

static bool StartAudioCaptureGraph(MfMp4EncoderContext* ctx, int32_t audioDeviceIndex)
{
    if (!ctx || audioDeviceIndex < 0) return false;

    std::vector<DeviceEntryInfo> audios;
    std::vector<IMoniker*> monikers;
    if (!EnumerateCategoryDevices(CLSID_AudioInputDeviceCategory, audios, &monikers) ||
        audioDeviceIndex >= static_cast<int32_t>(monikers.size()))
    {
        for (auto* m : monikers) SafeRelease(m);
        return false;
    }

    HRESULT hr = CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER,
        IID_IGraphBuilder, reinterpret_cast<void**>(&ctx->audioGraph));
    if (FAILED(hr)) goto audio_fail;

    hr = CoCreateInstance(CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER,
        IID_ICaptureGraphBuilder2, reinterpret_cast<void**>(&ctx->audioBuilder));
    if (FAILED(hr)) goto audio_fail;

    hr = ctx->audioBuilder->SetFiltergraph(ctx->audioGraph);
    if (FAILED(hr)) goto audio_fail;

    hr = monikers[audioDeviceIndex]->BindToObject(
        nullptr, nullptr, IID_IBaseFilter, reinterpret_cast<void**>(&ctx->audioCapFilter));
    if (FAILED(hr) || !ctx->audioCapFilter) goto audio_fail;

    hr = ctx->audioGraph->AddFilter(ctx->audioCapFilter, L"AudioCaptureFilter");
    if (FAILED(hr)) goto audio_fail;

    hr = ctx->audioBuilder->FindPin(
        ctx->audioCapFilter, PINDIR_OUTPUT, &PIN_CATEGORY_CAPTURE, &MEDIATYPE_Audio, FALSE, 0, &ctx->audioOutPin);
    if (FAILED(hr) || !ctx->audioOutPin)
    {
        hr = ctx->audioBuilder->FindPin(
            ctx->audioCapFilter, PINDIR_OUTPUT, nullptr, &MEDIATYPE_Audio, FALSE, 0, &ctx->audioOutPin);
    }
    if (FAILED(hr) || !ctx->audioOutPin) goto audio_fail;

    ctx->audioSinkFilter = new AudioSinkFilter();
    ctx->audioSinkPin = new AudioSinkPin(ctx->audioSinkFilter);
    ctx->audioSinkFilter->SetPin(ctx->audioSinkPin);
    ctx->audioSinkPin->SetPcmCallback(ctx, &OnCapturedAudioPcm);

    hr = ctx->audioGraph->AddFilter(ctx->audioSinkFilter, L"AudioSinkFilter");
    if (FAILED(hr)) goto audio_fail;

    hr = ctx->audioOutPin->Connect(ctx->audioSinkPin, nullptr);
    if (FAILED(hr)) goto audio_fail;

    hr = ctx->audioGraph->QueryInterface(IID_IMediaControl, reinterpret_cast<void**>(&ctx->audioControl));
    if (FAILED(hr) || !ctx->audioControl) goto audio_fail;

    hr = ctx->audioControl->Run();
    if (FAILED(hr)) goto audio_fail;

    for (auto* m : monikers) SafeRelease(m);
    return true;

audio_fail:
    for (auto* m : monikers) SafeRelease(m);
    StopAndReleaseAudioGraph(ctx);
    return false;
}

// ★ 手入力で調整する音声ズレ補正（フレーム数）
// 正の値: 音声を遅らせる（映像より音が早いときに増やす）
// 負の値: 音声を早める
static constexpr int32_t kAudioSyncOffsetFrames = 0;

static int64_t ComputeAudioSyncOffset100ns(int32_t fpsNum, int32_t fpsDen) noexcept
{
    if (kAudioSyncOffsetFrames == 0) return 0;
    const int32_t num = (fpsNum > 0) ? fpsNum : 60000;
    const int32_t den = (fpsDen > 0) ? fpsDen : 1001;
    const double frameDur100ns = (10'000'000.0 * static_cast<double>(den)) / static_cast<double>(num);
    return static_cast<int64_t>(std::llround(frameDur100ns * static_cast<double>(kAudioSyncOffsetFrames)));
}

static void FlushAudioSamplesUpToClock(MfMp4EncoderContext* ctx, bool flushRemaining)
{
    if (!ctx || !ctx->hasAudioStream || !ctx->sinkWriter || !ctx->hasRecordStartQpc) return;
    if (!ctx->hasFirstVideoFrameWritten) return;

    const uint32_t sampleRate = (ctx->audioSampleRate > 0) ? static_cast<uint32_t>(ctx->audioSampleRate) : kDefaultAudioSampleRate;
    const uint32_t channels   = (ctx->audioChannels > 0)   ? static_cast<uint32_t>(ctx->audioChannels)   : kDefaultAudioChannels;
    const uint32_t blockAlign = channels * sizeof(int16_t);
    constexpr uint32_t kChunkFrames = 1024;

    const int64_t elapsed100ns = ElapsedHundredNsSinceStart(ctx);
    const uint64_t bucket = static_cast<uint64_t>(std::max<int64_t>(0, elapsed100ns) / 600'000'000LL);

    const int64_t audioOffset100ns = ComputeAudioSyncOffset100ns(ctx->videoFpsNum, ctx->videoFpsDen);
    const int64_t audioElapsed100ns = elapsed100ns - audioOffset100ns;
    const uint64_t targetFramesByClock = static_cast<uint64_t>(
        std::max<int64_t>(0, (audioElapsed100ns * static_cast<int64_t>(sampleRate)) / 10'000'000LL));

    std::lock_guard<std::mutex> lock(ctx->audioMtx);
    ComputeInitialSilencePadding(ctx);

    const uint64_t maxLeadFrames = sampleRate / 4;
    const uint64_t queuedFramesNow = ctx->pcmQueue.size() / channels;
    if (!flushRemaining && (ctx->emittedAudioSamplesPerCh + queuedFramesNow) > targetFramesByClock + maxLeadFrames)
    {
        const uint64_t excessFrames = (ctx->emittedAudioSamplesPerCh + queuedFramesNow) - (targetFramesByClock + maxLeadFrames);
        const size_t dropFrames = static_cast<size_t>(std::min<uint64_t>(queuedFramesNow, excessFrames));
        ctx->pcmQueue.erase(ctx->pcmQueue.begin(), ctx->pcmQueue.begin() + dropFrames * channels);
        ctx->audioLeadTrimFrames += dropFrames;
    }

    int chunksThisCall = 0;
    constexpr int kMaxChunksPerCall = 8;

    while (true)
    {
        if (!flushRemaining && chunksThisCall >= kMaxChunksPerCall)
            break;

        const uint64_t queuedFrames = ctx->pcmQueue.size() / channels;
        const uint64_t availableFrames = ctx->pendingSilencePadFrames + queuedFrames;

        if (!flushRemaining && ctx->emittedAudioSamplesPerCh + kChunkFrames > targetFramesByClock)
            break;
        if (!flushRemaining && availableFrames < kChunkFrames)
            break;
        if (flushRemaining && availableFrames == 0)
            break;

        const size_t takeFrames = flushRemaining
            ? static_cast<size_t>(std::min<uint64_t>(kChunkFrames, availableFrames))
            : kChunkFrames;
        const uint32_t outBytes = static_cast<uint32_t>(takeFrames * blockAlign);

        std::vector<int16_t> chunk(takeFrames * channels, 0);
        size_t offsetFrames = 0;
        if (ctx->pendingSilencePadFrames > 0)
        {
            const size_t padTake = static_cast<size_t>(std::min<uint64_t>(takeFrames, ctx->pendingSilencePadFrames));
            ctx->pendingSilencePadFrames -= padTake;
            offsetFrames = padTake;
        }
        if (takeFrames > offsetFrames)
        {
            const size_t pcmTake = takeFrames - offsetFrames;
            const size_t copyBytes = pcmTake * blockAlign;
            std::memcpy(chunk.data() + offsetFrames * channels, ctx->pcmQueue.data(), copyBytes);
            ctx->pcmQueue.erase(ctx->pcmQueue.begin(), ctx->pcmQueue.begin() + pcmTake * channels);
        }

        const int64_t pts100ns = static_cast<int64_t>(
            (ctx->emittedAudioSamplesPerCh * 10'000'000ULL) / sampleRate);
        const int64_t nextPts100ns = static_cast<int64_t>(
            ((ctx->emittedAudioSamplesPerCh + takeFrames) * 10'000'000ULL) / sampleRate);
        const int64_t dur100ns = std::max<int64_t>(1, nextPts100ns - pts100ns);

        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(MFCreateMemoryBuffer(outBytes, &buf))) break;

        BYTE* dst = nullptr;
        if (SUCCEEDED(buf->Lock(&dst, nullptr, nullptr)))
        {
            std::memcpy(dst, chunk.data(), outBytes);
            buf->Unlock();
            buf->SetCurrentLength(outBytes);
        }

        ComPtr<IMFSample> sample;
        if (FAILED(MFCreateSample(&sample))) break;
        if (FAILED(sample->AddBuffer(buf.Get()))) break;
        if (FAILED(sample->SetSampleTime(pts100ns))) break;
        if (FAILED(sample->SetSampleDuration(dur100ns))) break;
        if (FAILED(ctx->sinkWriter->WriteSample(ctx->audioStreamIndex, sample.Get()))) break;

        ctx->emittedAudioSamplesPerCh += takeFrames;
        ctx->audioChunksWritten++;
        chunksThisCall++;
    }

    const size_t queuedSamplesSnap = ctx->pcmQueue.size();
    const uint64_t emittedSamplesSnap = ctx->emittedAudioSamplesPerCh;

    if (bucket > ctx->lastLoggedBucket)
    {
        ctx->lastLoggedBucket = bucket;
        QueryPerformanceCounter(&ctx->lastSyncLogQpc);

        const double videoPtsMs = ctx->hasVideoPts ? (ctx->lastVideoPts100ns / 10000.0) : 0.0;
        const double audioPtsMs = (static_cast<double>(emittedSamplesSnap) * 1000.0) /
                                  static_cast<double>(sampleRate);

        char syncBuf[384];
        std::snprintf(syncBuf, sizeof(syncBuf),
            "[SYNC] stage=periodic bucket=%llu videoPtsMs=%.1f audioPtsMs=%.1f elapsedQpcMs=%.1f pcmQueueCount=%zu ch=%u audDrop=%llu audTrim=%llu audChunks=%llu dupBurst=%llu maxDup=%u\n",
            static_cast<unsigned long long>(bucket),
            videoPtsMs,
            audioPtsMs,
            elapsed100ns / 10000.0,
            queuedSamplesSnap,
            channels,
            static_cast<unsigned long long>(ctx->audioOverflowDrops),
            static_cast<unsigned long long>(ctx->audioLeadTrimFrames),
            static_cast<unsigned long long>(ctx->audioChunksWritten),
            static_cast<unsigned long long>(ctx->dupBurstEvents),
            ctx->maxDupStreak);
        OutputDebugStringA(syncBuf);
    }
}

static std::wstring GetActivateFriendlyName(IMFActivate* activate)
{
    if (!activate) return L"Unknown";
    LPWSTR name = nullptr;
    UINT32 len = 0;
    if (SUCCEEDED(activate->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &len)) && name)
    {
        std::wstring result(name, len);
        CoTaskMemFree(name);
        return result;
    }
    return L"Unnamed MFT";
}

static bool ContainsIgnoreCase(const std::wstring& hay, const wchar_t* needle)
{
    std::wstring hLower = hay;
    std::wstring nLower = needle;
    std::transform(hLower.begin(), hLower.end(), hLower.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    std::transform(nLower.begin(), nLower.end(), nLower.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return hLower.find(nLower) != std::wstring::npos;
}

static bool TryCreateIntelDxgiDeviceManager(
    ComPtr<ID3D11Device>& outDevice,
    ComPtr<ID3D11DeviceContext>& outContext,
    ComPtr<IMFDXGIDeviceManager>& outManager,
    UINT& outResetToken,
    std::wstring& outAdapterDesc)
{
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory)
    {
        return false;
    }

    ComPtr<IDXGIAdapter1> intelAdapter;
    for (UINT i = 0; ; ++i)
    {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND)
        {
            break;
        }

        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc)))
        {
            if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 && desc.VendorId == 0x8086)
            {
                intelAdapter = adapter;
                outAdapterDesc = desc.Description;
                break;
            }
        }
    }

    if (!intelAdapter)
    {
        return false;
    }

    UINT createFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0
    };
    D3D_FEATURE_LEVEL actualLevel = D3D_FEATURE_LEVEL_11_0;

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    HRESULT hr = D3D11CreateDevice(
        intelAdapter.Get(),
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        createFlags,
        featureLevels,
        _countof(featureLevels),
        D3D11_SDK_VERSION,
        &device,
        &actualLevel,
        &context);
    if (FAILED(hr) || !device || !context)
    {
        return false;
    }

    ComPtr<ID3D10Multithread> multithread;
    if (SUCCEEDED(device.As(&multithread)) && multithread)
    {
        multithread->SetMultithreadProtected(TRUE);
    }

    UINT resetToken = 0;
    ComPtr<IMFDXGIDeviceManager> manager;
    hr = MFCreateDXGIDeviceManager(&resetToken, &manager);
    if (FAILED(hr) || !manager)
    {
        return false;
    }

    hr = manager->ResetDevice(device.Get(), resetToken);
    if (FAILED(hr))
    {
        return false;
    }

    outDevice = device;
    outContext = context;
    outManager = manager;
    outResetToken = resetToken;
    return true;
}


static ComPtr<IMFActivate> FindEncoderActivate(UINT32 flags, bool preferIntelQsv, std::wstring& outName)
{
    MFT_REGISTER_TYPE_INFO outType{};
    outType.guidMajorType = MFMediaType_Video;
    outType.guidSubtype = MFVideoFormat_H264;

    IMFActivate** ppActivate = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFTEnumEx(
        MFT_CATEGORY_VIDEO_ENCODER,
        flags,
        nullptr,
        &outType,
        &ppActivate,
        &count);

    ComPtr<IMFActivate> chosen;
    if (SUCCEEDED(hr) && ppActivate && count > 0)
    {
        for (UINT32 i = 0; i < count; ++i)
        {
            IMFActivate* act = ppActivate[i];
            if (!act) continue;

            std::wstring name = GetActivateFriendlyName(act);
            std::wprintf(L"[CaptureBridge][MF] Candidate[%u]: %s\n", i, name.c_str());

            bool isQsv =
                ContainsIgnoreCase(name, L"Intel") ||
                ContainsIgnoreCase(name, L"Quick Sync") ||
                ContainsIgnoreCase(name, L"QSV");

            if (!preferIntelQsv || isQsv)
            {
                chosen = act;
                outName = name;
                break;
            }
        }

        for (UINT32 i = 0; i < count; ++i)
        {
            if (ppActivate[i])
            {
                ppActivate[i]->Release();
            }
        }
        CoTaskMemFree(ppActivate);
    }

    return chosen;
}

static bool TryApplyLowLatencySettings(IMFTransform* transform)
{
    if (!transform) return false;

    ComPtr<ICodecAPI> codecApi;
    if (FAILED(transform->QueryInterface(IID_PPV_ARGS(&codecApi))) || !codecApi)
    {
        return false;
    }

    bool appliedAny = false;

    auto trySetUi4 = [&](const GUID& guid, ULONG val, const char* label) {
        if (codecApi->IsSupported(&guid) != S_OK) return;
        VARIANT v{};
        VariantInit(&v);
        v.vt = VT_UI4;
        v.ulVal = val;
        const HRESULT hr = codecApi->SetValue(&guid, &v);
        std::printf("[CaptureBridge][MF] Set %s=%lu hr=0x%08lX\n",
            label, static_cast<unsigned long>(val), static_cast<unsigned long>(hr));
        if (SUCCEEDED(hr)) appliedAny = true;
        VariantClear(&v);
    };

    auto trySetBool = [&](const GUID& guid, bool enabled, const char* label) {
        if (codecApi->IsSupported(&guid) != S_OK) return;
        VARIANT v{};
        VariantInit(&v);
        v.vt = VT_BOOL;
        v.boolVal = enabled ? VARIANT_TRUE : VARIANT_FALSE;
        const HRESULT hr = codecApi->SetValue(&guid, &v);
        std::printf("[CaptureBridge][MF] Set %s=%d hr=0x%08lX\n",
            label, enabled ? 1 : 0, static_cast<unsigned long>(hr));
        if (SUCCEEDED(hr)) appliedAny = true;
        VariantClear(&v);
    };

    trySetBool(CODECAPI_AVLowLatencyMode, true, "LowLatencyMode");
    trySetUi4(CODECAPI_AVEncMPVGOPSize, 0, "GOPSize(0)");
    trySetUi4(CODECAPI_AVEncVideoMaxNumRefFrame, 1, "MaxNumRefFrame");

    return appliedAny;
}

static bool TryApplyQualitySettings(IMFTransform* transform, int fixedQuality)
{
    if (!transform) return false;

    ComPtr<ICodecAPI> codecApi;
    if (FAILED(transform->QueryInterface(IID_PPV_ARGS(&codecApi))) || !codecApi)
    {
        return false;
    }

    const int clamped = std::clamp(fixedQuality, 0, 100);
    bool appliedAny = false;

    VARIANT modeVar{};
    VariantInit(&modeVar);
    modeVar.vt = VT_UI4;
    modeVar.ulVal = eAVEncCommonRateControlMode_Quality;
    if (codecApi->IsSupported(&CODECAPI_AVEncCommonRateControlMode) == S_OK)
    {
        HRESULT hrMode = codecApi->SetValue(&CODECAPI_AVEncCommonRateControlMode, &modeVar);
        std::printf("[CaptureBridge][MF] Set RateControlMode=Quality hr=0x%08lX\n", static_cast<unsigned long>(hrMode));
        if (SUCCEEDED(hrMode)) appliedAny = true;
    }
    VariantClear(&modeVar);

    VARIANT qVar{};
    VariantInit(&qVar);
    qVar.vt = VT_UI4;
    qVar.ulVal = static_cast<ULONG>(clamped);
    if (codecApi->IsSupported(&CODECAPI_AVEncCommonQuality) == S_OK)
    {
        HRESULT hrQ = codecApi->SetValue(&CODECAPI_AVEncCommonQuality, &qVar);
        std::printf("[CaptureBridge][MF] Set CommonQuality=%d hr=0x%08lX\n", clamped, static_cast<unsigned long>(hrQ));
        if (SUCCEEDED(hrQ)) appliedAny = true;
    }
    VariantClear(&qVar);

    TryApplyLowLatencySettings(transform);
    return appliedAny;
}


static void ConvertYuy2ToNv12Direct(
    const uint8_t* yuy2,
    int width,
    int height,
    uint8_t* nv12Dst) noexcept
{
    const size_t w = static_cast<size_t>(width);
    const size_t h = static_cast<size_t>(height);
    const size_t srcStride = w * 2;
    const size_t yPlaneSize = w * h;

    uint8_t* yPlane = nv12Dst;
    uint8_t* uvPlane = nv12Dst + yPlaneSize;

    for (size_t y = 0; y < h; y += 2)
    {
        const uint8_t* row0 = yuy2 + y * srcStride;
        const uint8_t* row1 = (y + 1 < h) ? (row0 + srcStride) : row0;

        uint8_t* yRow0 = yPlane + y * w;
        uint8_t* yRow1 = yPlane + (y + 1 < h ? (y + 1) : y) * w;
        uint8_t* uvRow = uvPlane + (y / 2) * w;

        for (size_t x = 0; x + 1 < w; x += 2)
        {
            const size_t i0 = x * 2;
            const size_t i1 = x * 2;
//            const size_t i1 = (y + 1 < h) ? (x * 2) : (x * 2);

            // YUY2 レイアウト: [Y0, U, Y1, V]
            yRow0[x + 0] = row0[i0 + 0];
            yRow0[x + 1] = row0[i0 + 2];
            yRow1[x + 0] = row1[i1 + 0];
            yRow1[x + 1] = row1[i1 + 2];

            const int uAvg = (static_cast<int>(row0[i0 + 1]) + static_cast<int>(row1[i1 + 1]) + 1) >> 1;
            const int vAvg = (static_cast<int>(row0[i0 + 3]) + static_cast<int>(row1[i1 + 3]) + 1) >> 1;

            uvRow[x + 0] = ClampRangeU8(uAvg, 16, 240);
            uvRow[x + 1] = ClampRangeU8(vAvg, 16, 240);
        }
    }
}

static void ConvertI420ToNv12Direct(
    const uint8_t* i420,
    int width,
    int height,
    uint8_t* nv12Dst) noexcept
{
    const size_t w = static_cast<size_t>(width);
    const size_t h = static_cast<size_t>(height);
    const size_t ySize = w * h;
    const size_t uvW = w / 2;
    const size_t uvH = h / 2;
    const size_t uSize = uvW * uvH;

    const uint8_t* srcY = i420;
    const uint8_t* srcU = i420 + ySize;
    const uint8_t* srcV = srcU + uSize;

    uint8_t* dstY = nv12Dst;
    uint8_t* dstUv = nv12Dst + ySize;

    std::memcpy(dstY, srcY, ySize);

    for (size_t y = 0; y < uvH; ++y)
    {
        const uint8_t* uRow = srcU + y * uvW;
        const uint8_t* vRow = srcV + y * uvW;
        uint8_t* uvRow = dstUv + y * w;
        for (size_t x = 0; x < uvW; ++x)
        {
            uvRow[x * 2 + 0] = uRow[x];
            uvRow[x * 2 + 1] = vRow[x];
        }
    }
}


static void CleanupMfContext(MfMp4EncoderContext* ctx)
{
    if (!ctx) return;
    ctx->acceptAudioPcm.store(false, std::memory_order_release);
    ctx->writingStarted = false;
    ctx->hasAudioStream = false;
    ctx->audioStreamIndex = MF_SINK_WRITER_INVALID_STREAM_INDEX;
    ctx->hasRecordStartQpc = false;
    ctx->lastVideoPts100ns = 0;
    ctx->hasVideoPts = false;
    ctx->emittedAudioSamplesPerCh = 0;

    ctx->audioOverflowDrops = 0;
    ctx->audioLeadTrimFrames = 0;
    ctx->audioChunksWritten = 0;
    ctx->dupStreak = 0;
    ctx->maxDupStreak = 0;
    ctx->dupBurstEvents = 0;

    ctx->audioGraphPrestarted = false;
    ctx->hasLoggedFirstAudioPcm = false;
    ctx->measuredAudioLead100ns = 0;
    ctx->pendingSilencePadFrames = 0;
    ctx->decidedInitialAudioPad = false;

    ctx->hasFirstVideoFrameWritten = false;
    ctx->lastSyncLogQpc = {};
    ctx->lastLoggedBucket = 0;

    StopAndReleaseAudioGraph(ctx);

    {
        std::lock_guard<std::mutex> lock(ctx->audioMtx);
        ctx->pcmQueue.clear();
    }

    ctx->encoderTransform.Reset();
    ctx->sinkWriter.Reset();
    ctx->dxgiDeviceManager.Reset();
    ctx->d3dContext.Reset();
    ctx->d3dDevice.Reset();
    ctx->dxgiResetToken = 0;

    if (ctx->mfStarted)
    {
        MFShutdown();
        ctx->mfStarted = false;
    }
}

static VideoProcAmpProperty ToDsProcAmpProp(int32_t propId)
{
    switch (propId)
    {
    case CB_PROC_BRIGHTNESS:             return VideoProcAmp_Brightness;
    case CB_PROC_CONTRAST:               return VideoProcAmp_Contrast;
    case CB_PROC_HUE:                    return VideoProcAmp_Hue;
    case CB_PROC_SATURATION:             return VideoProcAmp_Saturation;
    case CB_PROC_SHARPNESS:              return VideoProcAmp_Sharpness;
    case CB_PROC_GAMMA:                  return VideoProcAmp_Gamma;
    case CB_PROC_COLOR_ENABLE:           return VideoProcAmp_ColorEnable;
    case CB_PROC_WHITE_BALANCE:          return VideoProcAmp_WhiteBalance;
    case CB_PROC_BACKLIGHT_COMPENSATION: return VideoProcAmp_BacklightCompensation;
    case CB_PROC_GAIN:                   return VideoProcAmp_Gain;
    default:                             return VideoProcAmp_Brightness;
    }
}

static CameraControlProperty ToDsCameraProp(int32_t propId)
{
    switch (propId)
    {
    case CB_CAM_PAN:      return CameraControl_Pan;
    case CB_CAM_TILT:     return CameraControl_Tilt;
    case CB_CAM_ROLL:     return CameraControl_Roll;
    case CB_CAM_ZOOM:     return CameraControl_Zoom;
    case CB_CAM_EXPOSURE: return CameraControl_Exposure;
    case CB_CAM_IRIS:     return CameraControl_Iris;
    case CB_CAM_FOCUS:    return CameraControl_Focus;
    default:              return CameraControl_Pan;
    }
}

static void QuerySingleProcAmp(IBaseFilter* filter, int32_t propId, CbCameraControlSpec& out)
{
    out = {};
    out.kind = CB_CTRL_PROC_AMP;
    out.propertyId = propId;
    if (!filter) return;

    IAMVideoProcAmp* procAmp = nullptr;
    if (FAILED(filter->QueryInterface(IID_IAMVideoProcAmp, reinterpret_cast<void**>(&procAmp))) || !procAmp)
    {
        return;
    }

    const VideoProcAmpProperty dsProp = ToDsProcAmpProp(propId);
    long minV = 0, maxV = 0, stepV = 1, defV = 0, caps = 0;
    HRESULT hr = procAmp->GetRange(dsProp, &minV, &maxV, &stepV, &defV, &caps);
    if (SUCCEEDED(hr) && maxV >= minV)
    {
        long curV = defV, curFlags = VideoProcAmp_Flags_Manual;
        procAmp->Get(dsProp, &curV, &curFlags);

        out.supported = 1;
        out.autoSupported = ((caps & VideoProcAmp_Flags_Auto) != 0) ? 1 : 0;
        out.isAuto = ((curFlags & VideoProcAmp_Flags_Auto) != 0) ? 1 : 0;
        out.minVal = static_cast<int32_t>(minV);
        out.maxVal = static_cast<int32_t>(maxV);
        out.stepVal = (stepV > 0) ? static_cast<int32_t>(stepV) : 1;
        out.defaultVal = static_cast<int32_t>(defV);
        out.currentVal = static_cast<int32_t>(curV);
    }

    SafeRelease(procAmp);
}

static void QuerySingleCameraControl(IBaseFilter* filter, int32_t propId, CbCameraControlSpec& out)
{
    out = {};
    out.kind = CB_CTRL_CAMERA;
    out.propertyId = propId;
    if (!filter) return;

    IAMCameraControl* camCtrl = nullptr;
    if (FAILED(filter->QueryInterface(IID_IAMCameraControl, reinterpret_cast<void**>(&camCtrl))) || !camCtrl)
    {
        return;
    }

    const CameraControlProperty dsProp = ToDsCameraProp(propId);
    long minV = 0, maxV = 0, stepV = 1, defV = 0, caps = 0;
    HRESULT hr = camCtrl->GetRange(dsProp, &minV, &maxV, &stepV, &defV, &caps);
    if (SUCCEEDED(hr) && maxV >= minV)
    {
        long curV = defV, curFlags = CameraControl_Flags_Manual;
        camCtrl->Get(dsProp, &curV, &curFlags);

        out.supported = 1;
        out.autoSupported = ((caps & CameraControl_Flags_Auto) != 0) ? 1 : 0;
        out.isAuto = ((curFlags & CameraControl_Flags_Auto) != 0) ? 1 : 0;
        out.minVal = static_cast<int32_t>(minV);
        out.maxVal = static_cast<int32_t>(maxV);
        out.stepVal = (stepV > 0) ? static_cast<int32_t>(stepV) : 1;
        out.defaultVal = static_cast<int32_t>(defV);
        out.currentVal = static_cast<int32_t>(curV);
    }

    SafeRelease(camCtrl);
}

static void FillAllControlSpecs(IBaseFilter* filter, std::vector<CbCameraControlSpec>& outList)
{
    outList.clear();
    outList.reserve(17);

    for (int32_t p = CB_PROC_BRIGHTNESS; p <= CB_PROC_GAIN; ++p)
    {
        CbCameraControlSpec spec{};
        QuerySingleProcAmp(filter, p, spec);
        outList.push_back(spec);
    }

    for (int32_t p = CB_CAM_PAN; p <= CB_CAM_FOCUS; ++p)
    {
        CbCameraControlSpec spec{};
        QuerySingleCameraControl(filter, p, spec);
        outList.push_back(spec);
    }
}

static HRESULT ApplySingleControl(IBaseFilter* filter, int32_t kind, int32_t propertyId, int32_t value, int32_t isAuto)
{
    if (!filter) return E_POINTER;

    if (kind == CB_CTRL_PROC_AMP)
    {
        IAMVideoProcAmp* procAmp = nullptr;
        HRESULT hr = filter->QueryInterface(IID_IAMVideoProcAmp, reinterpret_cast<void**>(&procAmp));
        if (FAILED(hr) || !procAmp) return E_NOINTERFACE;

        const long flags = (isAuto != 0) ? VideoProcAmp_Flags_Auto : VideoProcAmp_Flags_Manual;
        hr = procAmp->Set(ToDsProcAmpProp(propertyId), static_cast<long>(value), flags);
        SafeRelease(procAmp);
        return hr;
    }

    if (kind == CB_CTRL_CAMERA)
    {
        IAMCameraControl* camCtrl = nullptr;
        HRESULT hr = filter->QueryInterface(IID_IAMCameraControl, reinterpret_cast<void**>(&camCtrl));
        if (FAILED(hr) || !camCtrl) return E_NOINTERFACE;

        const long flags = (isAuto != 0) ? CameraControl_Flags_Auto : CameraControl_Flags_Manual;
        hr = camCtrl->Set(ToDsCameraProp(propertyId), static_cast<long>(value), flags);
        SafeRelease(camCtrl);
        return hr;
    }

    return E_INVALIDARG;
}

static bool TryGetActiveFilterForDevice(int32_t deviceIndex, IBaseFilter** outFilter)
{
    if (!outFilter) return false;
    *outFilter = nullptr;

    for (auto& slot : g_slots)
    {
        std::lock_guard<std::mutex> lock(slot.state.mtx);
        if (slot.state.capFilter && slot.hasLastOptions && slot.lastOptions.deviceIndex == deviceIndex)
        {
            *outFilter = slot.state.capFilter;
            (*outFilter)->AddRef();
            return true;
        }
    }

    std::lock_guard<std::mutex> lock(g_state.mtx);
    if (g_state.capFilter && g_hasLastOptions && g_lastOptions.deviceIndex == deviceIndex)
    {
        *outFilter = g_state.capFilter;
        (*outFilter)->AddRef();
        return true;
    }
    return false;
}

static HRESULT BindTemporaryFilter(int32_t deviceIndex, IBaseFilter** outFilter, bool& outDidCoInit)
{
    outDidCoInit = false;
    if (!outFilter) return E_POINTER;
    *outFilter = nullptr;

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    outDidCoInit = SUCCEEDED(hrCo);

    std::vector<std::wstring> names;
    std::vector<IMoniker*> monikers;
    if (!EnumerateVideoMonikers(names, &monikers) || deviceIndex < 0 || deviceIndex >= static_cast<int>(monikers.size()))
    {
        for (auto* m : monikers) SafeRelease(m);
        if (outDidCoInit) CoUninitialize();
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    }

    HRESULT hr = monikers[deviceIndex]->BindToObject(
        nullptr, nullptr, IID_IBaseFilter, reinterpret_cast<void**>(outFilter));

    for (auto* m : monikers) SafeRelease(m);
    if (FAILED(hr) && outDidCoInit)
    {
        CoUninitialize();
        outDidCoInit = false;
    }
    return hr;
}

static std::wstring NormalizeLower(const std::wstring& s)
{
    std::wstring out = s;
    std::transform(out.begin(), out.end(), out.begin(),
        [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return out;
}

// DevicePath から "vid_xxxx&pid_yyyy" とその直後のインスタンス文字列を抽出
static void ExtractUsbKeyAndInstance(const std::wstring& devicePath, std::wstring& outVidPid, std::wstring& outInstance)
{
    outVidPid.clear();
    outInstance.clear();
    std::wstring lower = NormalizeLower(devicePath);

    size_t vidPos = lower.find(L"vid_");
    if (vidPos == std::wstring::npos) return;

    size_t hashAfterVid = lower.find(L'#', vidPos);
    if (hashAfterVid == std::wstring::npos)
    {
        outVidPid = lower.substr(vidPos);
        return;
    }

    outVidPid = lower.substr(vidPos, hashAfterVid - vidPos);
    // "&mi_00" などのインターフェース番号を除いたベース VID/PID を作る
    size_t miPos = outVidPid.find(L"&mi_");
    if (miPos != std::wstring::npos)
    {
        outVidPid = outVidPid.substr(0, miPos);
    }

    size_t instStart = hashAfterVid + 1;
    size_t hashAfterInst = lower.find(L'#', instStart);
    if (hashAfterInst != std::wstring::npos)
    {
        outInstance = lower.substr(instStart, hashAfterInst - instStart);
    }
    else
    {
        outInstance = lower.substr(instStart);
    }
}


static std::wstring DevicePathToInstanceId(const std::wstring& devicePath)
{
    // 例: \\?\usb#vid_3564&pid_fefe&mi_00#7&xxxx&0&0000#{65e8773d-...}
    std::wstring lower = NormalizeLower(devicePath);
    size_t prefix = 0;
    if (lower.rfind(L"\\\\?\\", 0) == 0 || lower.rfind(L"\\\\.\\", 0) == 0)
    {
        prefix = 4;
    }

    size_t guidPos = lower.find(L"#{", prefix);
    if (guidPos == std::wstring::npos || guidPos <= prefix)
    {
        return L"";
    }

    std::wstring id = lower.substr(prefix, guidPos - prefix);
    for (auto& ch : id)
    {
        if (ch == L'#') ch = L'\\';
    }
    return id;
}

static std::wstring GetParentDeviceInstanceId(const std::wstring& instanceId, int levels = 1)
{
    if (instanceId.empty() || levels <= 0)
    {
        return L"";
    }

    DEVINST cur = 0;
    if (CM_Locate_DevNodeW(&cur, const_cast<DEVINSTID_W>(instanceId.c_str()), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
    {
        return L"";
    }

    for (int i = 0; i < levels; ++i)
    {
        DEVINST parent = 0;
        if (CM_Get_Parent(&parent, cur, 0) != CR_SUCCESS)
        {
            return L"";
        }
        cur = parent;
    }

    wchar_t buf[MAX_DEVICE_ID_LEN]{};
    if (CM_Get_Device_IDW(cur, buf, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS)
    {
        return L"";
    }
    return NormalizeLower(buf);
}

static std::wstring ResolvePnpParentIdForDevice(
    const DeviceEntryInfo& entry,
    const std::vector<DeviceEntryInfo>& allEntries,
    size_t selfIndex)
{
    // 1. DevicePath から直接 PnP インスタンスID を復元して親を取得
    const std::wstring instId = DevicePathToInstanceId(entry.devicePath);
    if (!instId.empty())
    {
        const std::wstring parent1 = GetParentDeviceInstanceId(instId, 1);
        if (!parent1.empty())
        {
            return parent1;
        }
    }

    // 2. 音声側などで DevicePath が USB 形式でない場合の補助:
    //    同一 FriendlyName の出現順で CM_Get_Enum_Flags / Enumerate 側から補完する余地を残す
    const std::wstring targetLower = NormalizeLower(entry.friendlyName);
    if (targetLower.empty())
    {
        return L"";
    }

    int ordinal = 0;
    for (size_t i = 0; i < selfIndex; ++i)
    {
        if (NormalizeLower(allEntries[i].friendlyName) == targetLower)
        {
            ordinal++;
        }
    }

    int matched = 0;
    ULONG listLen = 0;
    if (CM_Get_Device_ID_List_SizeW(&listLen, nullptr, CM_GETIDLIST_FILTER_NONE) != CR_SUCCESS || listLen == 0)
    {
        return L"";
    }

    std::vector<wchar_t> idList(listLen, L'\0');
    if (CM_Get_Device_ID_ListW(nullptr, idList.data(), listLen, CM_GETIDLIST_FILTER_NONE) != CR_SUCCESS)
    {
        return L"";
    }

    for (const wchar_t* p = idList.data(); *p != L'\0'; p += wcslen(p) + 1)
    {
        std::wstring idLower = NormalizeLower(p);
        if (idLower.find(L"usb\\") != 0) continue;

        DEVINST cur = 0;
        if (CM_Locate_DevNodeW(&cur, const_cast<DEVINSTID_W>(p), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
        {
            continue;
        }

        ULONG descLen = 0;
        CONFIGRET cr = CM_Get_DevNode_Registry_PropertyW(cur, CM_DRP_FRIENDLYNAME, nullptr, nullptr, &descLen, 0);
        if (cr != CR_BUFFER_SMALL || descLen == 0)
        {
            cr = CM_Get_DevNode_Registry_PropertyW(cur, CM_DRP_DEVICEDESC, nullptr, nullptr, &descLen, 0);
            if (cr != CR_BUFFER_SMALL || descLen == 0) continue;
        }

        std::vector<wchar_t> descBuf(descLen / sizeof(wchar_t) + 2, L'\0');
        if (CM_Get_DevNode_Registry_PropertyW(cur, CM_DRP_FRIENDLYNAME, nullptr, descBuf.data(), &descLen, 0) != CR_SUCCESS &&
            CM_Get_DevNode_Registry_PropertyW(cur, CM_DRP_DEVICEDESC, nullptr, descBuf.data(), &descLen, 0) != CR_SUCCESS)
        {
            continue;
        }

        std::wstring descLower = NormalizeLower(descBuf.data());
        if (descLower.find(targetLower) != std::wstring::npos || targetLower.find(descLower) != std::wstring::npos)
        {
            if (matched == ordinal)
            {
                return GetParentDeviceInstanceId(idLower, 1);
            }
            matched++;
        }
    }

    return L"";
}

static void PairLog(const wchar_t* text)
{
    if (!text) return;
    OutputDebugStringW(text);

    static std::mutex s_logMtx;
    std::lock_guard<std::mutex> lock(s_logMtx);

    wchar_t tempDir[MAX_PATH]{};
    if (GetTempPathW(_countof(tempDir), tempDir) == 0) return;

    std::wstring logPath = std::wstring(tempDir) + L"CaptureBridge_pair.log";
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, logPath.c_str(), L"a, ccs=UTF-8") == 0 && fp)
    {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        std::fwprintf(fp, L"[%02u:%02u:%02u.%03u] %s",
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, text);
        std::fclose(fp);
    }
}

static void PairLogFmt(const wchar_t* fmt, ...)
{
    wchar_t buf[1536];
    va_list args;
    va_start(args, fmt);
    std::vswprintf(buf, _countof(buf), fmt, args);
    va_end(args);
    PairLog(buf);
}

static std::wstring ExtractVidPidOnly(const std::wstring& s)
{
    std::wstring lower = NormalizeLower(s);
    size_t pos = lower.find(L"vid_");
    if (pos == std::wstring::npos || pos + 17 > lower.size()) return L"";
    if (lower.compare(pos + 8, 5, L"&pid_") == 0)
    {
        return lower.substr(pos, 17);
    }
    return L"";
}

struct AudioPnpInfo
{
    std::wstring friendlyName;
    std::wstring mmdevInstanceId;
    std::wstring usbParentId;
};

static std::wstring QueryUsbParentFromMmdevInstanceId(const std::wstring& mmdevId)
{
    if (mmdevId.empty()) return L"";

    DEVINST cur = 0;
    if (CM_Locate_DevNodeW(&cur, const_cast<DEVINSTID_W>(mmdevId.c_str()), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
    {
        return L"";
    }

    for (int depth = 0; depth < 8; ++depth)
    {
        DEVINST parent = 0;
        if (CM_Get_Parent(&parent, cur, 0) != CR_SUCCESS) break;
        cur = parent;

        wchar_t idBuf[MAX_DEVICE_ID_LEN]{};
        if (CM_Get_Device_IDW(cur, idBuf, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS)
        {
            std::wstring idLower = NormalizeLower(idBuf);
            if (idLower.rfind(L"usb\\vid_", 0) == 0 && idLower.find(L"&mi_") == std::wstring::npos)
            {
                return idLower;
            }
        }
    }
    return L"";
}

static void EnumerateAudioUsbParentsViaMmdevice(std::vector<AudioPnpInfo>& outList)
{
    outList.clear();

    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (FAILED(hr) || !enumerator) return;

    ComPtr<IMMDeviceCollection> collection;
    hr = enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &collection);
    if (FAILED(hr) || !collection) return;

    UINT count = 0;
    if (FAILED(collection->GetCount(&count))) return;

    for (UINT i = 0; i < count; ++i)
    {
        ComPtr<IMMDevice> dev;
        if (FAILED(collection->Item(i, &dev)) || !dev) continue;

        AudioPnpInfo info{};
        LPWSTR devId = nullptr;
        if (SUCCEEDED(dev->GetId(&devId)) && devId)
        {
            info.mmdevInstanceId = NormalizeLower(L"SWD\\MMDEVAPI\\" + std::wstring(devId));
            CoTaskMemFree(devId);
        }

        ComPtr<IPropertyStore> store;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &store)) && store)
        {
            PROPVARIANT var{};
            PropVariantInit(&var);
            if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &var)) && var.vt == VT_LPWSTR && var.pwszVal)
            {
                info.friendlyName = var.pwszVal;
            }
            PropVariantClear(&var);
        }

        info.usbParentId = QueryUsbParentFromMmdevInstanceId(info.mmdevInstanceId);
        outList.push_back(std::move(info));
    }
}

static std::wstring ResolveAudioUsbParent(
    const DeviceEntryInfo& audioEntry,
    const std::vector<AudioPnpInfo>& mmList,
    std::vector<bool>& mmUsed)
{
    const std::wstring aName = NormalizeLower(audioEntry.friendlyName);

    // 1. 完全一致
    for (size_t i = 0; i < mmList.size(); ++i)
    {
        if (mmUsed[i] || mmList[i].usbParentId.empty()) continue;
        if (NormalizeLower(mmList[i].friendlyName) == aName)
        {
            mmUsed[i] = true;
            return mmList[i].usbParentId;
        }
    }

    // 2. 部分一致（"(2- OBSBOT Meet SE Audio)" 表記ゆれ吸収）
    for (size_t i = 0; i < mmList.size(); ++i)
    {
        if (mmUsed[i] || mmList[i].usbParentId.empty()) continue;
        const std::wstring mName = NormalizeLower(mmList[i].friendlyName);
        if (!mName.empty() && (aName.find(mName) != std::wstring::npos || mName.find(aName) != std::wstring::npos))
        {
            mmUsed[i] = true;
            return mmList[i].usbParentId;
        }
    }

    return L"";
}

static void LogPairingCandidates(
    const std::vector<DeviceEntryInfo>& videos,
    const std::vector<DeviceEntryInfo>& audios,
    const std::vector<std::wstring>& audioParents)
{
    PairLogFmt(L"=== Pairing Candidates (VID=%zu, AUD=%zu) ===\n", videos.size(), audios.size());
    for (size_t i = 0; i < videos.size(); ++i)
    {
        const std::wstring inst = DevicePathToInstanceId(videos[i].devicePath);
        const std::wstring p1 = inst.empty() ? L"" : GetParentDeviceInstanceId(inst, 1);
        const std::wstring p2 = p1.empty() ? L"" : GetParentDeviceInstanceId(p1, 1);
        const std::wstring vp = ExtractVidPidOnly(videos[i].devicePath);
        PairLogFmt(L"[Pair][VID %zu] name=\"%s\" vp=%s p1=%s p2=%s\n",
            i, videos[i].friendlyName.c_str(), vp.c_str(), p1.c_str(), p2.c_str());
    }
    for (size_t i = 0; i < audios.size(); ++i)
    {
        const std::wstring vp = ExtractVidPidOnly(audios[i].devicePath);
        const std::wstring mmParent = (i < audioParents.size()) ? audioParents[i] : L"";
        PairLogFmt(L"[Pair][AUD %zu] name=\"%s\" vp=%s mmParent=%s\n",
            i, audios[i].friendlyName.c_str(), vp.c_str(), mmParent.c_str());
    }
}

static void RunPairingRegressionCheck(
    const std::vector<DeviceEntryInfo>& videos,
    const std::vector<DeviceEntryInfo>& audios,
    const std::vector<std::wstring>& audioParents,
    int32_t currentVidIndex,
    int32_t currentAudIndex)
{
    // 1. AUD 側の mmParent 空チェック（USB/複合マイク候補を優先監視）
    size_t emptyUsbAudioCount = 0;
    for (size_t i = 0; i < audios.size(); ++i)
    {
        const std::wstring nameLower = NormalizeLower(audios[i].friendlyName);
        const bool isUsbCandidate =
            (audios[i].devicePath.find(L"@device:cm:") != std::wstring::npos) ||
            (nameLower.find(L"obsbot") != std::wstring::npos);

        if (isUsbCandidate && (i >= audioParents.size() || audioParents[i].empty()))
        {
            emptyUsbAudioCount++;
            PairLogFmt(L"[Pair][REGRESSION][WARN] AUD %zu has empty mmParent (name=\"%s\")\n",
                i, audios[i].friendlyName.c_str());
        }
    }

    // 2. VID 0 / VID 1 のペアリング結果が重複または -1 でないか確認
    if (videos.size() >= 2)
    {
        const std::wstring v0Parent = GetParentDeviceInstanceId(DevicePathToInstanceId(videos[0].devicePath), 1);
        const std::wstring v1Parent = GetParentDeviceInstanceId(DevicePathToInstanceId(videos[1].devicePath), 1);

        if (!v0Parent.empty() && !v1Parent.empty() && v0Parent != v1Parent)
        {
            int32_t aud0 = -1;
            int32_t aud1 = -1;
            for (size_t i = 0; i < audios.size(); ++i)
            {
                if (i < audioParents.size() && audioParents[i] == v0Parent && aud0 < 0)
                    aud0 = static_cast<int32_t>(i);
                if (i < audioParents.size() && audioParents[i] == v1Parent && aud1 < 0)
                    aud1 = static_cast<int32_t>(i);
            }

            if (aud0 < 0 || aud1 < 0 || aud0 == aud1)
            {
                PairLogFmt(
                    L"[Pair][REGRESSION][FAIL] VID0/VID1 distinct check failed: aud0=%d aud1=%d emptyUsbAudio=%zu\n",
                    aud0, aud1, emptyUsbAudioCount);
            }
            else
            {
                PairLogFmt(
                    L"[Pair][REGRESSION][OK] VID0->AUD%d, VID1->AUD%d, emptyUsbAudio=%zu (cur VID=%d->AUD=%d)\n",
                    aud0, aud1, emptyUsbAudioCount, currentVidIndex, currentAudIndex);
            }
        }
    }
}

static int32_t FindPairedAudioIndexInternal(int32_t videoDeviceIndex)
{
    std::vector<DeviceEntryInfo> videos;
    std::vector<DeviceEntryInfo> audios;
    if (!EnumerateCategoryDevices(CLSID_VideoInputDeviceCategory, videos, nullptr) ||
        !EnumerateCategoryDevices(CLSID_AudioInputDeviceCategory, audios, nullptr))
    {
        PairLogFmt(L"[Pair][ERR] EnumerateCategoryDevices failed for VID=%d\n", videoDeviceIndex);
        return -1;
    }

    if (videoDeviceIndex < 0 || videoDeviceIndex >= static_cast<int32_t>(videos.size()) || audios.empty())
    {
        return -1;
    }

    std::vector<AudioPnpInfo> mmList;
    EnumerateAudioUsbParentsViaMmdevice(mmList);
    std::vector<bool> mmUsed(mmList.size(), false);

    std::vector<std::wstring> audioParents(audios.size());
    for (size_t i = 0; i < audios.size(); ++i)
    {
        audioParents[i] = ResolveAudioUsbParent(audios[i], mmList, mmUsed);
    }

    LogPairingCandidates(videos, audios, audioParents);

    const auto& targetVid = videos[videoDeviceIndex];
    const std::wstring vInst = DevicePathToInstanceId(targetVid.devicePath);
    const std::wstring vParent1 = vInst.empty() ? L"" : GetParentDeviceInstanceId(vInst, 1);
    const std::wstring vVidPid = ExtractVidPidOnly(targetVid.devicePath);
    const std::wstring vNameLower = NormalizeLower(targetVid.friendlyName);

    int32_t pairedIndex = -1;

    // 0. MMDevice 経由の親 USB ノード完全一致（最優先・同型2台を分離）
    if (!vParent1.empty())
    {
        for (size_t i = 0; i < audios.size(); ++i)
        {
            if (!audioParents[i].empty() && audioParents[i] == vParent1)
            {
                PairLogFmt(L"[Pair][HIT mmParent] VID=%d -> AUD=%zu (parent=%s)\n",
                    videoDeviceIndex, i, audioParents[i].c_str());
                pairedIndex = static_cast<int32_t>(i);
                goto done;
            }
        }
    }

    // 1. 同一 VID/PID の出現順（ordinal）一致
    if (!vVidPid.empty())
    {
        int vidOrdinal = 0;
        for (int i = 0; i < videoDeviceIndex; ++i)
        {
            if (ExtractVidPidOnly(videos[i].devicePath) == vVidPid) vidOrdinal++;
        }

        int audOrdinal = 0;
        for (size_t i = 0; i < audios.size(); ++i)
        {
            const std::wstring aName = NormalizeLower(audios[i].friendlyName);
            if (aName.find(L"obsbot") != std::wstring::npos || ExtractVidPidOnly(audios[i].devicePath) == vVidPid)
            {
                if (audOrdinal == vidOrdinal)
                {
                    PairLogFmt(L"[Pair][HIT ordinal] VID=%d (ord=%d) -> AUD=%zu\n",
                        videoDeviceIndex, vidOrdinal, i);
                    pairedIndex = static_cast<int32_t>(i);
                    goto done;
                }
                audOrdinal++;
            }
        }
    }

    // 2. FriendlyName 部分一致
    if (!vNameLower.empty())
    {
        for (size_t i = 0; i < audios.size(); ++i)
        {
            const std::wstring aNameLower = NormalizeLower(audios[i].friendlyName);
            if (aNameLower.find(vNameLower) != std::wstring::npos ||
                vNameLower.find(aNameLower) != std::wstring::npos)
            {
                PairLogFmt(L"[Pair][HIT name] VID=%d -> AUD=%zu\n", videoDeviceIndex, i);
                pairedIndex = static_cast<int32_t>(i);
                goto done;
            }
        }
    }

    PairLogFmt(L"[Pair][MISS] VID=%d -> -1\n", videoDeviceIndex);
    pairedIndex = -1;

done:
    RunPairingRegressionCheck(videos, audios, audioParents, videoDeviceIndex, pairedIndex);
    return pairedIndex;
}


static bool IsMjpgFourcc(uint32_t fcc) noexcept
{
    return fcc == 0x47504A4D /* 'MJPG' */ ||
           fcc == 0x67706A6D /* 'mjpg' */;
}


static bool DecodeMjpgToBgra(
    const uint8_t* jpgData,
    size_t jpgSize,
    int expectedW,
    int expectedH,
    std::vector<uint8_t>& outBgra,
    int& outW,
    int& outH,
    double* outDecodeMs = nullptr)
{
    if (outDecodeMs) *outDecodeMs = 0.0;

    outBgra.clear();
    outW = 0;
    outH = 0;

    if (!jpgData || jpgSize < 4) return false;
    if (!(jpgData[0] == 0xFF && jpgData[1] == 0xD8)) return false; // JPEG SOI

    thread_local ScopedComInit tlsComInit;
    thread_local ComPtr<IWICImagingFactory> tlsFactory;

    if (!tlsFactory)
    {
        HRESULT hrInit = CoCreateInstance(
            CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&tlsFactory));
        if (FAILED(hrInit) || !tlsFactory) return false;
    }

    ComPtr<IWICStream> stream;
    HRESULT hr = tlsFactory->CreateStream(&stream);
    if (FAILED(hr) || !stream) return false;

    hr = stream->InitializeFromMemory(
        const_cast<BYTE*>(reinterpret_cast<const BYTE*>(jpgData)),
        static_cast<DWORD>(jpgSize));
    if (FAILED(hr)) return false;

    ComPtr<IWICBitmapDecoder> decoder;
    hr = tlsFactory->CreateDecoderFromStream(
        stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(hr) || !decoder) return false;

    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr) || !frame) return false;

    UINT w = 0, h = 0;
    hr = frame->GetSize(&w, &h);
    if (FAILED(hr) || w == 0 || h == 0) return false;
    if (expectedW > 0 && expectedH > 0 &&
        (static_cast<int>(w) != expectedW || static_cast<int>(h) != expectedH))
    {
        return false;
    }

    ComPtr<IWICFormatConverter> converter;
    hr = tlsFactory->CreateFormatConverter(&converter);
    if (FAILED(hr) || !converter) return false;

    hr = converter->Initialize(
        frame.Get(),
        GUID_WICPixelFormat32bppBGRA,
        WICBitmapDitherTypeNone,
        nullptr,
        0.0,
        WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) return false;

    LARGE_INTEGER freq{}, tStart{}, tEnd{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&tStart);

    const size_t stride = static_cast<size_t>(w) * 4;
    outBgra.resize(stride * static_cast<size_t>(h));
    hr = converter->CopyPixels(
        nullptr,
        static_cast<UINT>(stride),
        static_cast<UINT>(outBgra.size()),
        outBgra.data());

    QueryPerformanceCounter(&tEnd);
    if (outDecodeMs && freq.QuadPart > 0)
    {
        *outDecodeMs = (tEnd.QuadPart - tStart.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
    }

    if (FAILED(hr))
    {
        outBgra.clear();
        return false;
    }

    outW = static_cast<int>(w);
    outH = static_cast<int>(h);
    return true;
}

// よく使う PCM 候補（環境やエンコーダ仕様に合わせて調整可能）
constexpr CbAudioFormatInfo kFallbackAudioFormats[] = {
    { 48000, 2, 16 },
    { 44100, 2, 16 },
    { 48000, 1, 16 },
};

void AppendFallbackAudioFormats(std::vector<CbAudioFormatInfo>& outList)
{
    outList.assign(std::begin(kFallbackAudioFormats), std::end(kFallbackAudioFormats));
}

bool IsSupportedAudioFormat(int32_t sampleRate, int32_t channels, int32_t bitsPerSample)
{
    if (sampleRate <= 0 || channels <= 0 || bitsPerSample <= 0)
    {
        return false;
    }

    for (const auto& fmt : kFallbackAudioFormats)
    {
        if (fmt.sampleRate == sampleRate &&
            fmt.channels == channels &&
            fmt.bitsPerSample == bitsPerSample)
        {
            return true;
        }
    }
    return false;
}

bool QueryAudioFormats(int32_t audioDeviceIndex, std::vector<CbAudioFormatInfo>& outList)
{
    outList.clear();
    if (audioDeviceIndex < 0)
    {
        return false;
    }

    ScopedComInit comInit;
    std::vector<DeviceEntryInfo> audios;
    std::vector<IMoniker*> monikers;
    if (!EnumerateCategoryDevices(CLSID_AudioInputDeviceCategory, audios, &monikers) ||
        audioDeviceIndex >= static_cast<int32_t>(monikers.size()))
    {
        for (auto* m : monikers) SafeRelease(m);
        AppendFallbackAudioFormats(outList);
        return true;
    }

    IBaseFilter* capFilter = nullptr;
    HRESULT hr = monikers[audioDeviceIndex]->BindToObject(
        nullptr, nullptr, IID_IBaseFilter, reinterpret_cast<void**>(&capFilter));

    bool gotCaps = false;
    if (SUCCEEDED(hr) && capFilter)
    {
        IEnumPins* enumPins = nullptr;
        if (SUCCEEDED(capFilter->EnumPins(&enumPins)) && enumPins)
        {
            IPin* pin = nullptr;
            while (enumPins->Next(1, &pin, nullptr) == S_OK)
            {
                PIN_DIRECTION dir = PINDIR_INPUT;
                if (SUCCEEDED(pin->QueryDirection(&dir)) && dir == PINDIR_OUTPUT)
                {
                    IAMStreamConfig* pConfig = nullptr;
                    if (SUCCEEDED(pin->QueryInterface(IID_IAMStreamConfig, reinterpret_cast<void**>(&pConfig))) && pConfig)
                    {
                        int count = 0, capSize = 0;
                        if (SUCCEEDED(pConfig->GetNumberOfCapabilities(&count, &capSize)) && count > 0)
                        {
                            std::vector<BYTE> scc(static_cast<size_t>(std::max(capSize, 1)));
                            for (int i = 0; i < count; ++i)
                            {
                                AM_MEDIA_TYPE* pmt = nullptr;
                                if (FAILED(pConfig->GetStreamCaps(i, &pmt, scc.data())) || !pmt) continue;

                                if (pmt->formattype == FORMAT_WaveFormatEx &&
                                    pmt->pbFormat &&
                                    pmt->cbFormat >= sizeof(WAVEFORMATEX))
                                {
                                    const auto* wfx = reinterpret_cast<const WAVEFORMATEX*>(pmt->pbFormat);
                                    int32_t rate = static_cast<int32_t>(wfx->nSamplesPerSec);
                                    int32_t ch   = static_cast<int32_t>(wfx->nChannels);
                                    int32_t bps  = static_cast<int32_t>(wfx->wBitsPerSample);

                                    if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                                        pmt->cbFormat >= sizeof(WAVEFORMATEXTENSIBLE))
                                    {
                                        const auto* wfex = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(pmt->pbFormat);
                                        if (wfex->Samples.wValidBitsPerSample > 0)
                                        {
                                            bps = static_cast<int32_t>(wfex->Samples.wValidBitsPerSample);
                                        }
                                    }

                                    if (rate > 0 && ch > 0 && bps > 0)
                                    {
                                        bool exists = false;
                                        for (const auto& existing : outList)
                                        {
                                            if (existing.sampleRate == rate &&
                                                existing.channels == ch &&
                                                existing.bitsPerSample == bps)
                                            {
                                                exists = true;
                                                break;
                                            }
                                        }
                                        if (!exists)
                                        {
                                            outList.push_back(CbAudioFormatInfo{ rate, ch, bps });
                                        }
                                        gotCaps = true;
                                    }
                                }
                                FreeMediaTypeStruct(pmt);
                            }
                        }
                        SafeRelease(pConfig);
                    }
                }
                SafeRelease(pin);
            }
            SafeRelease(enumPins);
        }
    }

    SafeRelease(capFilter);
    for (auto* m : monikers) SafeRelease(m);

    if (!gotCaps || outList.empty())
    {
        AppendFallbackAudioFormats(outList);
    }
    return true;
}

    static bool MatchesEncoderKind(const std::wstring& name, CbEncoderKind kind)
    {
        switch (kind)
        {
        case CB_ENCODER_QSV:
            return ContainsIgnoreCase(name, L"Intel") ||
                ContainsIgnoreCase(name, L"Quick Sync") ||
                ContainsIgnoreCase(name, L"QSV");
        case CB_ENCODER_NVENC:
            return ContainsIgnoreCase(name, L"NVIDIA") ||
                ContainsIgnoreCase(name, L"NVENC");
        case CB_ENCODER_AMF:
            return ContainsIgnoreCase(name, L"AMD") ||
                ContainsIgnoreCase(name, L"AMF") ||
                ContainsIgnoreCase(name, L"VCE") ||
                ContainsIgnoreCase(name, L"Radeon");
        case CB_ENCODER_SOFTWARE:
            return ContainsIgnoreCase(name, L"Microsoft") ||
                ContainsIgnoreCase(name, L"H264 Encoder MFT") ||
                ContainsIgnoreCase(name, L"OpenH264");
        default:
            return true;
        }
    }

    static bool CanActivateEncoder(IMFActivate* act)
    {
        if (!act) return false;
        ComPtr<IMFTransform> mft;
        if (FAILED(act->ActivateObject(IID_PPV_ARGS(&mft))) || !mft)
        {
            return false;
        }
        act->ShutdownObject();
        return true;
    }

    static ComPtr<IMFActivate> FindEncoderActivateForKind(CbEncoderKind kind, std::wstring& outName)
    {
        MFT_REGISTER_TYPE_INFO outType{ MFMediaType_Video, MFVideoFormat_H264 };
        UINT32 enumFlags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER;
        if (kind == CB_ENCODER_SOFTWARE)
        {
            enumFlags = MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT |
                        MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER;
        }
        else if (kind == CB_ENCODER_AUTO)
        {
            enumFlags = MFT_ENUM_FLAG_ALL;
        }

        IMFActivate** ppActivate = nullptr;
        UINT32 count = 0;
        HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, enumFlags, nullptr, &outType, &ppActivate, &count);
        ComPtr<IMFActivate> chosen;
        if (SUCCEEDED(hr) && ppActivate && count > 0)
        {
            for (UINT32 i = 0; i < count; ++i)
            {
                IMFActivate* act = ppActivate[i];
                if (!act) continue;
                std::wstring name = GetActivateFriendlyName(act);

                if (kind == CB_ENCODER_SOFTWARE)
                {
                    bool isHw = ContainsIgnoreCase(name, L"Intel") ||
                                ContainsIgnoreCase(name, L"Quick Sync") ||
                                ContainsIgnoreCase(name, L"NVIDIA") ||
                                ContainsIgnoreCase(name, L"NVENC") ||
                                ContainsIgnoreCase(name, L"AMD") ||
                                ContainsIgnoreCase(name, L"AMF");
                    if (isHw) continue;
                }
                else if (kind != CB_ENCODER_AUTO && !MatchesEncoderKind(name, kind))
                {
                    continue;
                }

                if (CanActivateEncoder(act))
                {
                    chosen = act;
                    outName = name;
                    break;
                }
            }
            for (UINT32 i = 0; i < count; ++i)
            {
                if (ppActivate[i]) ppActivate[i]->Release();
            }
            CoTaskMemFree(ppActivate);
        }
        return chosen;
    }

    static uint32_t ProbeAvailableEncodersMask()
    {
        ScopedComInit comInit;
        HRESULT hrMf = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
        if (FAILED(hrMf)) return 0;

        uint32_t mask = 0;
        std::wstring tmpName;
        const CbEncoderKind kinds[] = {
            CB_ENCODER_QSV,
            CB_ENCODER_NVENC,
            CB_ENCODER_AMF,
            CB_ENCODER_SOFTWARE
        };
        for (CbEncoderKind k : kinds)
        {
            if (FindEncoderActivateForKind(k, tmpName))
            {
                mask |= (1u << static_cast<uint32_t>(k));
            }
        }

        MFShutdown();
        return mask;
    }


} // namespace

extern "C" {

CB_API int32_t cb_copy_latest_frame_ex(
    uint8_t* dstBuffer,
    int32_t dstCapacity,
    int32_t* outWidth,
    int32_t* outHeight,
    uint32_t* outSubtypeFourcc,
    int32_t* outBytesCopied)
{
    if (outBytesCopied) *outBytesCopied = 0;

    std::lock_guard<std::mutex> lock(g_state.mtx);
    if (outWidth) *outWidth = g_state.width;
    if (outHeight) *outHeight = g_state.height;
    if (outSubtypeFourcc) *outSubtypeFourcc = g_state.subtypeFourcc;

    const int dataBytes = static_cast<int>(g_state.latestFrame.size());
    if (dataBytes <= 0 || g_state.latestFrame.empty())
    {
        return 0;
    }

    if (!dstBuffer || dstCapacity < dataBytes)
    {
        return dataBytes;
    }

    std::memcpy(dstBuffer, g_state.latestFrame.data(), static_cast<size_t>(dataBytes));
    if (outBytesCopied) *outBytesCopied = dataBytes;
    return dataBytes;
}

CB_API void cb_stop_capture()
{
    StopAndCleanupState();
}

CB_API int32_t cb_get_stats(uint64_t* outFrameCount, int64_t* outLastTimestamp, int32_t* outWidth, int32_t* outHeight)
{
    if (g_reconnecting.load(std::memory_order_acquire))
    {
        if (outFrameCount) *outFrameCount = 0;
        if (outLastTimestamp) *outLastTimestamp = 0;
        if (outWidth) *outWidth = 0;
        if (outHeight) *outHeight = 0;
        return 0;
    }

    if (outFrameCount) *outFrameCount = g_state.frameCount.load(std::memory_order_relaxed);
    if (outLastTimestamp) *outLastTimestamp = g_state.lastTimestamp.load(std::memory_order_relaxed);

    std::lock_guard<std::mutex> lock(g_state.mtx);
    if (outWidth) *outWidth = g_state.width;
    if (outHeight) *outHeight = g_state.height;
    return 0;
}

CB_API int32_t cb_copy_latest_frame(uint8_t* dstBuffer, int32_t dstCapacity, int32_t* outWidth, int32_t* outHeight, int32_t* outBytesCopied)
{
    uint32_t fcc = 0;
    return cb_copy_latest_frame_ex(dstBuffer, dstCapacity, outWidth, outHeight, &fcc, outBytesCopied);
}

CB_API int32_t cb_get_device_count()
{
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::vector<std::wstring> names;
    bool ok = EnumerateVideoMonikers(names, nullptr);
    if (SUCCEEDED(hrCo)) CoUninitialize();
    return ok ? static_cast<int32_t>(names.size()) : -1;
}

CB_API int32_t cb_get_device_name(int32_t deviceIndex, wchar_t* outName, int32_t maxChars)
{
    if (!outName || maxChars <= 0 || deviceIndex < 0) return -1;
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::vector<std::wstring> names;
    bool ok = EnumerateVideoMonikers(names, nullptr);
    if (SUCCEEDED(hrCo)) CoUninitialize();

    if (!ok || deviceIndex >= static_cast<int>(names.size())) return -1;
    wcsncpy_s(outName, static_cast<size_t>(maxChars), names[deviceIndex].c_str(), _TRUNCATE);
    return static_cast<int32_t>(wcslen(outName));
}

CB_API int32_t cb_get_format_count(int32_t deviceIndex)
{
    std::vector<CbFormatInfo> list;
    if (!QueryDeviceFormats(deviceIndex, list)) return -1;
    return static_cast<int32_t>(list.size());
}

CB_API int32_t cb_get_formats(int32_t deviceIndex, CbFormatInfo* outFormats, int32_t maxCount)
{
    std::vector<CbFormatInfo> list;
    if (!QueryDeviceFormats(deviceIndex, list)) return -1;
    const int total = static_cast<int>(list.size());
    if (!outFormats || maxCount <= 0) return total;

    const int copyCount = (total < maxCount) ? total : maxCount;
    std::memcpy(outFormats, list.data(), static_cast<size_t>(copyCount) * sizeof(CbFormatInfo));
    return copyCount;
}

CB_API int32_t cb_start_capture_ex(const CbStartOptions* options)
{
    if (!options) return E_POINTER;

    CbStartOptions opt = *options;
    if (opt.retryCount < 0) opt.retryCount = 0;
    if (opt.retryDelayMs < 0) opt.retryDelayMs = 200;

    StopAndCleanupState();

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        std::lock_guard<std::mutex> lock(g_state.mtx);
        g_lastOptions = opt;
        g_hasLastOptions = true;
        g_lastCoInitHr = hrCo;
    }

    int lastErr = E_FAIL;
    for (int attempt = 0; attempt <= opt.retryCount; ++attempt)
    {
        if (attempt > 0)
        {
            std::printf("[CaptureBridge] Reconnect attempt %d/%d after %dms...\n",
                attempt, opt.retryCount, opt.retryDelayMs);
            std::fflush(stdout);

            IGraphBuilder* graph = nullptr;
            ICaptureGraphBuilder2* builder = nullptr;
            IMediaControl* control = nullptr;
            IBaseFilter* capFilter = nullptr;
            SampleSinkPin* sinkPin = nullptr;
            IPin* capOutPin = nullptr;
            {
                std::lock_guard<std::mutex> lock(g_state.mtx);
                graph = g_state.graph;
                builder = g_state.builder;
                control = g_state.control;
                capFilter = g_state.capFilter;
                sinkPin = g_state.sinkPin;
                capOutPin = g_state.capOutPin;
                g_state.graph = nullptr;
                g_state.builder = nullptr;
                g_state.control = nullptr;
                g_state.capFilter = nullptr;
                g_state.sinkPin = nullptr;
                g_state.capOutPin = nullptr;
            }
            ReleaseGraphHandles(graph, builder, control, capFilter, sinkPin, capOutPin);
            Sleep(static_cast<DWORD>(opt.retryDelayMs));
        }

        lastErr = TryStartOnce(opt);
        if (lastErr == 0)
        {
            return 0;
        }
    }

    StopAndCleanupState();
    return lastErr;
}

CB_API int32_t cb_reconnect_capture()
{
    struct ReconnectGuard
    {
        ReconnectGuard() { g_reconnecting.store(true, std::memory_order_release); }
        ~ReconnectGuard() { g_reconnecting.store(false, std::memory_order_release); }
    } guard;

    CbStartOptions opt{};
    {
        std::lock_guard<std::mutex> lock(g_state.mtx);
        if (!g_hasLastOptions) return E_FAIL;
        opt = g_lastOptions;
    }
    if (opt.retryCount <= 0) opt.retryCount = 2;
    if (opt.retryDelayMs <= 0) opt.retryDelayMs = 500;
    return cb_start_capture_ex(&opt);
}

CB_API int32_t cb_start_capture(int32_t deviceIndex, int32_t width, int32_t height, double targetFps)
{
    CbStartOptions opt{};
    opt.deviceIndex = deviceIndex;
    opt.width = width;
    opt.height = height;
    opt.targetFps = targetFps;
    opt.preferredFormat = CB_FMT_UNKNOWN;
    opt.preferredFourcc = 0;
    opt.retryCount = 3;
    opt.retryDelayMs = 500;
    return cb_start_capture_ex(&opt);
}

CB_API int32_t cb_get_stream_info(CbStreamInfo* outInfo)
{
    if (!outInfo) return -1;
    std::lock_guard<std::mutex> lock(g_state.mtx);
    outInfo->isRunning = (g_state.control != nullptr) ? 1 : 0;
    outInfo->width = g_state.width;
    outInfo->height = g_state.height;
    outInfo->stride = ComputeStride(g_state.width, g_state.subtypeFourcc);
    outInfo->fps = g_lastOptions.targetFps;
    outInfo->subtypeFourcc = g_state.subtypeFourcc;
    outInfo->pixelFormat = ToPixelFormat(g_state.subtypeFourcc);
    outInfo->frameCount = g_state.frameCount.load(std::memory_order_relaxed);
    outInfo->lastTimestamp = g_state.lastTimestamp.load(std::memory_order_relaxed);
    outInfo->latestRawBytes = static_cast<int32_t>(g_state.latestFrame.size());
    return 0;
}

CB_API int32_t cb_copy_latest_raw_frame(
    uint8_t* dstBuffer,
    int32_t  dstCapacity,
    int32_t* outWidth,
    int32_t* outHeight,
    int32_t* outPixelFormat,
    int32_t* outBytesCopied)
{
    uint32_t fcc = 0;
    int copied = 0;
    int rc = cb_copy_latest_frame_ex(dstBuffer, dstCapacity, outWidth, outHeight, &fcc, &copied);
    if (outPixelFormat) *outPixelFormat = static_cast<int32_t>(ToPixelFormat(fcc));
    if (outBytesCopied) *outBytesCopied = copied;
    return rc;
}

CB_API int32_t cb_copy_latest_bgra_frame(
    uint8_t* dstBuffer,
    int32_t  dstCapacity,
    int32_t* outWidth,
    int32_t* outHeight,
    int32_t* outBytesCopied)
{
    if (outBytesCopied) *outBytesCopied = 0;

    int w = 0, h = 0;
    uint32_t fcc = 0;
    std::vector<uint8_t> tmpRaw;
    {
        std::lock_guard<std::mutex> lock(g_state.mtx);
        w = g_state.width;
        h = g_state.height;
        fcc = g_state.subtypeFourcc;
        if (w <= 0 || h <= 0 || g_state.latestFrame.empty()) return 0;
        tmpRaw = g_state.latestFrame;
    }

    if (outWidth) *outWidth = w;
    if (outHeight) *outHeight = h;

    const int reqBytes = w * h * 4;
    if (!dstBuffer || dstCapacity < reqBytes)
    {
        return reqBytes;
    }

    auto clampB = [](int v) -> uint8_t {
        return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
    };
    auto yuvToBgra = [&](int yVal, int uVal, int vVal) -> uint32_t {
        const int c = (yVal - 16) > 0 ? (yVal - 16) : 0;
        const int d = uVal - 128;
        const int e = vVal - 128;
        const uint32_t r = clampB((298 * c + 409 * e + 128) >> 8);
        const uint32_t g = clampB((298 * c - 100 * d - 208 * e + 128) >> 8);
        const uint32_t b = clampB((298 * c + 516 * d + 128) >> 8);
        return (0xFFu << 24) | (r << 16) | (g << 8) | b;
    };

    auto* dst32 = reinterpret_cast<uint32_t*>(dstBuffer);
    const size_t rawLen = tmpRaw.size();

    if (fcc == 0x3231564E && rawLen >= static_cast<size_t>(w) * h * 3 / 2) // NV12
    {
        const uint8_t* yPlane = tmpRaw.data();
        const uint8_t* uvPlane = yPlane + static_cast<size_t>(w) * h;
        for (int y = 0; y < h; ++y)
        {
            const uint8_t* yRow = yPlane + static_cast<size_t>(y) * w;
            const uint8_t* uvRow = uvPlane + (static_cast<size_t>(y) / 2) * w;
            uint32_t* dRow = dst32 + static_cast<size_t>(y) * w;
            for (int x = 0; x < w; ++x)
            {
                const size_t uvIdx = static_cast<size_t>(x & ~1);
                dRow[x] = yuvToBgra(yRow[x], uvRow[uvIdx], uvRow[uvIdx + 1]);
            }
        }
    }
    else if (fcc == 0x32595559 && rawLen >= static_cast<size_t>(w) * h * 2) // YUY2
    {
        for (int y = 0; y < h; ++y)
        {
            const uint8_t* sRow = tmpRaw.data() + static_cast<size_t>(y) * w * 2;
            uint32_t* dRow = dst32 + static_cast<size_t>(y) * w;
            for (int x = 0; x + 1 < w; x += 2)
            {
                const size_t i = static_cast<size_t>(x) * 2;
                dRow[x + 0] = yuvToBgra(sRow[i + 0], sRow[i + 1], sRow[i + 3]);
                dRow[x + 1] = yuvToBgra(sRow[i + 2], sRow[i + 1], sRow[i + 3]);
            }
        }
    }
    else if (fcc == 0x30323449 && rawLen >= static_cast<size_t>(w) * h * 3 / 2) // I420
    {
        const size_t ySize = static_cast<size_t>(w) * h;
        const size_t uvW = static_cast<size_t>(w) / 2;
        const uint8_t* yPlane = tmpRaw.data();
        const uint8_t* uPlane = yPlane + ySize;
        const uint8_t* vPlane = uPlane + uvW * (static_cast<size_t>(h) / 2);
        for (int y = 0; y < h; ++y)
        {
            const uint8_t* yRow = yPlane + static_cast<size_t>(y) * w;
            const uint8_t* uRow = uPlane + (static_cast<size_t>(y) / 2) * uvW;
            const uint8_t* vRow = vPlane + (static_cast<size_t>(y) / 2) * uvW;
            uint32_t* dRow = dst32 + static_cast<size_t>(y) * w;
            for (int x = 0; x < w; ++x)
            {
                const size_t cx = static_cast<size_t>(x) / 2;
                dRow[x] = yuvToBgra(yRow[x], uRow[cx], vRow[cx]);
            }
        }
    }
    else if (IsMjpgFourcc(fcc))
    {
        std::vector<uint8_t> decodedBgra;
        int decW = 0, decH = 0;
        if (!DecodeMjpgToBgra(tmpRaw.data(), rawLen, w, h, decodedBgra, decW, decH) ||
            decW != w || decH != h || decodedBgra.size() < static_cast<size_t>(reqBytes))
        {
            return -1;
        }
        std::memcpy(dstBuffer, decodedBgra.data(), static_cast<size_t>(reqBytes));
    }
    else
    {
        return -1;
    }

    if (outBytesCopied) *outBytesCopied = reqBytes;
    return reqBytes;
}

CB_API void* cb_mf_encoder_create()
{
    return new (std::nothrow) MfMp4EncoderContext();
}

CB_API int32_t cb_mf_encoder_start(
    void* handle,
    const wchar_t* outputPath,
    int32_t width,
    int32_t height,
    int32_t fpsNum,
    int32_t fpsDen,
    int32_t fixedQuality,
    int32_t preferHardware)
{
    auto* ctx = static_cast<MfMp4EncoderContext*>(handle);
    if (!ctx || !outputPath || width <= 0 || height <= 0 || (width % 2) != 0 || (height % 2) != 0)
    {
        return E_INVALIDARG;
    }

    std::lock_guard<std::mutex> lock(ctx->mtx);

    const bool keepPrestartedAudio =
        ctx->audioGraphPrestarted &&
        ctx->audioControl != nullptr &&
        ctx->audioDeviceIndex >= 0;

    if (!keepPrestartedAudio)
    {
        CleanupMfContext(ctx);
    }
    else
    {
        ctx->writingStarted = false;
        ctx->hasAudioStream = true;
        ctx->audioStreamIndex = MF_SINK_WRITER_INVALID_STREAM_INDEX;
        ctx->hasRecordStartQpc = false;
        ctx->lastVideoPts100ns = 0;
        ctx->hasVideoPts = false;
        ctx->emittedAudioSamplesPerCh = 0;
        ctx->hasFirstVideoFrameWritten = false;
        ctx->lastLoggedBucket = 0;
        ctx->measuredAudioLead100ns = 0;
        ctx->pendingSilencePadFrames = 0;
        ctx->decidedInitialAudioPad = false;
        ctx->encoderTransform.Reset();
        ctx->sinkWriter.Reset();
        ctx->dxgiDeviceManager.Reset();
        ctx->d3dContext.Reset();
        ctx->d3dDevice.Reset();
        ctx->dxgiResetToken = 0;
    }

    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr))
    {
        CleanupMfContext(ctx);
        return hr;
    }
    ctx->mfStarted = true;

    ctx->width = width;
    ctx->height = height;
    ctx->videoFpsNum = (fpsNum > 0) ? fpsNum : 60000;
    ctx->videoFpsDen = (fpsDen > 0) ? fpsDen : 1001;
    ctx->nv12Buffer.resize(static_cast<size_t>(width) * height * 3 / 2);
    ctx->encoderName = L"SinkWriter Auto";

    CbEncoderKind effectiveKind = static_cast<CbEncoderKind>(ctx->encoderEngine);
    if (effectiveKind == CB_ENCODER_AUTO)
    {
        effectiveKind = (preferHardware != 0) ? CB_ENCODER_QSV : CB_ENCODER_SOFTWARE;
    }

    const bool useHw = (effectiveKind != CB_ENCODER_SOFTWARE);
    std::wstring matchedName;
    ComPtr<IMFActivate> chosenActivate = FindEncoderActivateForKind(effectiveKind, matchedName);
    if (!chosenActivate && effectiveKind != CB_ENCODER_AUTO)
    {
        chosenActivate = FindEncoderActivateForKind(
            useHw ? CB_ENCODER_AUTO : CB_ENCODER_SOFTWARE,
            matchedName);
    }
    ctx->encoderName = matchedName.empty()
        ? (useHw ? L"SinkWriter HW" : L"SinkWriter SW")
        : matchedName;

    ComPtr<IMFAttributes> writerAttrs;
    if (SUCCEEDED(MFCreateAttributes(&writerAttrs, 4)) && writerAttrs)
    {
        writerAttrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, useHw ? TRUE : FALSE);
        writerAttrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
        writerAttrs->SetUINT32(MF_LOW_LATENCY, TRUE);

        if (effectiveKind == CB_ENCODER_QSV)
        {
            std::wstring intelDesc;
            if (TryCreateIntelDxgiDeviceManager(
                ctx->d3dDevice,
                ctx->d3dContext,
                ctx->dxgiDeviceManager,
                ctx->dxgiResetToken,
                intelDesc))
            {
                writerAttrs->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, ctx->dxgiDeviceManager.Get());
            }
        }
    }

    hr = MFCreateSinkWriterFromURL(outputPath, nullptr, writerAttrs.Get(), &ctx->sinkWriter);
    if (FAILED(hr))
    {
        CleanupMfContext(ctx);
        return hr;
    }

    const UINT32 num = static_cast<UINT32>((std::max)(1, fpsNum));
    const UINT32 den = static_cast<UINT32>((std::max)(1, fpsDen));
    const double effFps = static_cast<double>(num) / static_cast<double>(den);
    const int qClamped = std::clamp(fixedQuality, 0, 100);
    const double bps = static_cast<double>(ComputeH264BitrateBps(width, height, effFps, qClamped));

    ctx->videoStreamIndex = 0;
    ctx->audioStreamIndex = MF_SINK_WRITER_INVALID_STREAM_INDEX;
    ctx->hasAudioStream = keepPrestartedAudio;
    ctx->emittedAudioSamplesPerCh = 0;

    ComPtr<IMFMediaType> outType;
    hr = MFCreateMediaType(&outType);
    if (SUCCEEDED(hr)) hr = outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    if (SUCCEEDED(hr)) hr = MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(width), static_cast<UINT32>(height));
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, num, den);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (SUCCEEDED(hr)) hr = outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = outType->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(bps));
    if (SUCCEEDED(hr)) hr = ctx->sinkWriter->AddStream(outType.Get(), &ctx->videoStreamIndex);

    if (FAILED(hr))
    {
        CleanupMfContext(ctx);
        return hr;
    }

    ComPtr<IMFMediaType> inType;
    hr = MFCreateMediaType(&inType);
    if (SUCCEEDED(hr)) hr = inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    if (SUCCEEDED(hr)) hr = MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(width), static_cast<UINT32>(height));
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, num, den);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (SUCCEEDED(hr)) hr = inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = ctx->sinkWriter->SetInputMediaType(ctx->videoStreamIndex, inType.Get(), nullptr);

    if (FAILED(hr))
    {
        CleanupMfContext(ctx);
        return hr;
    }

    if (ctx->audioDeviceIndex >= 0)
    {
        const UINT32 audioRate = (ctx->audioSampleRate > 0) ? static_cast<UINT32>(ctx->audioSampleRate) : kDefaultAudioSampleRate;
        const UINT32 audioChannels = (ctx->audioChannels > 0) ? static_cast<UINT32>(ctx->audioChannels) : kDefaultAudioChannels;
        constexpr UINT32 audioBits = kDefaultAudioBits;
        const UINT32 audioAvgBytesPerSec = (ctx->audioBitrateBps > 0) ? static_cast<UINT32>(ctx->audioBitrateBps) / 8U : kAudioAvgBytesPerSec;
        const UINT32 audioBlockAlign = audioChannels * (audioBits / 8U);

        ComPtr<IMFMediaType> audioOutType;
        HRESULT hrAud = MFCreateMediaType(&audioOutType);
        if (SUCCEEDED(hrAud)) hrAud = audioOutType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        if (SUCCEEDED(hrAud)) hrAud = audioOutType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        if (SUCCEEDED(hrAud)) hrAud = audioOutType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, audioRate);
        if (SUCCEEDED(hrAud)) hrAud = audioOutType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, audioChannels);
        if (SUCCEEDED(hrAud)) hrAud = audioOutType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, audioBits);
        if (SUCCEEDED(hrAud)) hrAud = audioOutType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, audioAvgBytesPerSec);
        if (SUCCEEDED(hrAud)) hrAud = ctx->sinkWriter->AddStream(audioOutType.Get(), &ctx->audioStreamIndex);

        ComPtr<IMFMediaType> audioInType;
        if (SUCCEEDED(hrAud)) hrAud = MFCreateMediaType(&audioInType);
        if (SUCCEEDED(hrAud)) hrAud = audioInType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        if (SUCCEEDED(hrAud)) hrAud = audioInType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        if (SUCCEEDED(hrAud)) hrAud = audioInType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, audioRate);
        if (SUCCEEDED(hrAud)) hrAud = audioInType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, audioChannels);
        if (SUCCEEDED(hrAud)) hrAud = audioInType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, audioBits);
        if (SUCCEEDED(hrAud)) hrAud = audioInType->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, audioBlockAlign);
        if (SUCCEEDED(hrAud)) hrAud = audioInType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, audioRate * audioBlockAlign);
        if (SUCCEEDED(hrAud)) hrAud = ctx->sinkWriter->SetInputMediaType(ctx->audioStreamIndex, audioInType.Get(), nullptr);

        ctx->acceptAudioPcm.store(true, std::memory_order_release);
        if (SUCCEEDED(hrAud) && (keepPrestartedAudio || StartAudioCaptureGraph(ctx, ctx->audioDeviceIndex)))
        {
            ctx->hasAudioStream = true;
        }
        else
        {
            ctx->acceptAudioPcm.store(false, std::memory_order_release);
            StopAndReleaseAudioGraph(ctx);
            ctx->hasAudioStream = false;
            ctx->audioStreamIndex = MF_SINK_WRITER_INVALID_STREAM_INDEX;
        }
    }

    ComPtr<IMFSinkWriterEx> sinkWriterEx;
    if (SUCCEEDED(ctx->sinkWriter.As(&sinkWriterEx)) && sinkWriterEx)
    {
        for (DWORD idx = 0; idx < 4; ++idx)
        {
            GUID category = GUID_NULL;
            ComPtr<IMFTransform> mft;
            if (FAILED(sinkWriterEx->GetTransformForStream(ctx->videoStreamIndex, idx, &category, &mft)))
            {
                break;
            }
            if (category == MFT_CATEGORY_VIDEO_ENCODER && mft)
            {
                ctx->encoderTransform = mft;
                TryApplyQualitySettings(ctx->encoderTransform.Get(), fixedQuality);
                break;
            }
        }
    }

    if (!ctx->encoderTransform && chosenActivate)
    {
        ComPtr<IMFTransform> mft;
        if (SUCCEEDED(chosenActivate->ActivateObject(IID_PPV_ARGS(&mft))) && mft)
        {
            ctx->encoderTransform = mft;
            TryApplyQualitySettings(ctx->encoderTransform.Get(), fixedQuality);
        }
    }

    hr = ctx->sinkWriter->BeginWriting();
    if (FAILED(hr))
    {
        CleanupMfContext(ctx);
        return hr;
    }

    ctx->writingStarted = true;
    OutputDebugStringA("[SYNC] stage=start\n");
    return S_OK;
}

CB_API int32_t cb_mf_encoder_write_bgra(
    void* handle,
    const uint8_t* bgraData,
    int32_t width,
    int32_t height,
    int64_t ptsHundredNs,
    int64_t durationHundredNs)
{
    auto* ctx = static_cast<MfMp4EncoderContext*>(handle);
    if (!ctx || !bgraData) return E_POINTER;

    std::lock_guard<std::mutex> lock(ctx->mtx);
    if (!ctx->writingStarted || !ctx->sinkWriter) return E_UNEXPECTED;
    if (width != ctx->width || height != ctx->height) return E_INVALIDARG;

    const DWORD nv12Bytes = static_cast<DWORD>(static_cast<size_t>(width) * height * 3 / 2);

    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = MFCreateMemoryBuffer(nv12Bytes, &buffer);
    if (FAILED(hr)) return hr;

    BYTE* dst = nullptr;
    hr = buffer->Lock(&dst, nullptr, nullptr);
    if (SUCCEEDED(hr) && dst)
    {
        ConvertBgraToNv12Direct(bgraData, width, height, dst, ctx->activeSlotIndex);
        buffer->Unlock();
        buffer->SetCurrentLength(nv12Bytes);
    }

    ComPtr<IMFSample> sample;
    if (SUCCEEDED(hr)) hr = MFCreateSample(&sample);
    if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());
    if (SUCCEEDED(hr)) hr = sample->SetSampleTime(ptsHundredNs);
    if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(durationHundredNs);

    const bool isFirstFrame = !ctx->hasFirstVideoFrameWritten;
    if (SUCCEEDED(hr)) hr = ctx->sinkWriter->WriteSample(ctx->videoStreamIndex, sample.Get());
    if (SUCCEEDED(hr) && isFirstFrame)
    {
        QueryPerformanceFrequency(&ctx->qpcFreq);
        QueryPerformanceCounter(&ctx->recordStartQpc);
        ctx->lastSyncLogQpc = ctx->recordStartQpc;
        ctx->hasRecordStartQpc = true;
        ctx->hasFirstVideoFrameWritten = true;
        ctx->lastLoggedBucket = 0;
        ctx->emittedAudioSamplesPerCh = 0;
        ctx->decidedInitialAudioPad = false;
        ctx->pendingSilencePadFrames = 0;
    }

    if (SUCCEEDED(hr))
    {
        ctx->lastVideoPts100ns = std::max(ctx->lastVideoPts100ns, ptsHundredNs + durationHundredNs);
        ctx->hasVideoPts = true;
    }

    if (SUCCEEDED(hr) && ctx->hasAudioStream)
    {
        FlushAudioSamplesUpToClock(ctx, false);
    }

    return hr;
}

CB_API int32_t cb_mf_encoder_stop(void* handle)
{
    auto* ctx = static_cast<MfMp4EncoderContext*>(handle);
    if (!ctx) return E_POINTER;

    std::lock_guard<std::mutex> lock(ctx->mtx);
    HRESULT hr = S_OK;
    if (ctx->writingStarted && ctx->sinkWriter)
    {
        StopAndReleaseAudioGraph(ctx);
        if (ctx->hasAudioStream)
        {
            FlushAudioSamplesUpToClock(ctx, true);
        }
        hr = ctx->sinkWriter->Finalize();

const uint32_t sampleRate = (ctx->audioSampleRate > 0)
    ? static_cast<uint32_t>(ctx->audioSampleRate)
    : kDefaultAudioSampleRate;
const double videoPtsMs = ctx->hasVideoPts ? (ctx->lastVideoPts100ns / 10000.0) : 0.0;
const double audioPtsMs = (static_cast<double>(ctx->emittedAudioSamplesPerCh) * 1000.0) /
                          static_cast<double>(sampleRate);
size_t queuedSamples = 0;
{
    std::lock_guard<std::mutex> alock(ctx->audioMtx);
    queuedSamples = ctx->pcmQueue.size();
}

char stopBuf[384];
std::snprintf(stopBuf, sizeof(stopBuf),
    "[SYNC] stage=stop hr=0x%08lX videoPtsMs=%.1f audioPtsMs=%.1f pcmQueueCount=%zu audDrop=%llu audTrim=%llu maxDup=%u\n",
    static_cast<unsigned long>(hr), videoPtsMs, audioPtsMs, queuedSamples,
    static_cast<unsigned long long>(ctx->audioOverflowDrops),
    static_cast<unsigned long long>(ctx->audioLeadTrimFrames),
    ctx->maxDupStreak);
OutputDebugStringA(stopBuf);


    }
    CleanupMfContext(ctx);
    return hr;
}

CB_API int32_t cb_mf_encoder_set_audio_device(void* handle, int32_t audioDeviceIndex)
{
    auto* ctx = static_cast<MfMp4EncoderContext*>(handle);
    if (!ctx) return E_POINTER;

    std::lock_guard<std::mutex> lock(ctx->mtx);
    if (ctx->writingStarted) return E_UNEXPECTED;
    ctx->audioDeviceIndex = audioDeviceIndex;
    return S_OK;
}

CB_API void cb_mf_encoder_destroy(void* handle)
{
    auto* ctx = static_cast<MfMp4EncoderContext*>(handle);
    if (!ctx) return;
    {
        std::lock_guard<std::mutex> lock(ctx->mtx);
        CleanupMfContext(ctx);
    }
    delete ctx;
}

CB_API int32_t cb_mf_encoder_get_name(void* handle, wchar_t* buf, int32_t cchBuf)
{
    auto* ctx = static_cast<MfMp4EncoderContext*>(handle);
    if (!ctx || !buf || cchBuf <= 0) return 0;

    std::lock_guard<std::mutex> lock(ctx->mtx);
    size_t copyLen = (std::min)(ctx->encoderName.size(), static_cast<size_t>(cchBuf - 1));
    std::wmemcpy(buf, ctx->encoderName.c_str(), copyLen);
    buf[copyLen] = L'\0';
    return static_cast<int32_t>(copyLen);
}

CB_API int32_t cb_get_camera_controls(
    int32_t deviceIndex,
    CbCameraControlSpec* outSpecs,
    int32_t maxCount)
{
    if (!outSpecs || maxCount <= 0 || deviceIndex < 0) return -1;

    IBaseFilter* filter = nullptr;
    bool didCoInit = false;
    if (!TryGetActiveFilterForDevice(deviceIndex, &filter))
    {
        HRESULT hr = BindTemporaryFilter(deviceIndex, &filter, didCoInit);
        if (FAILED(hr) || !filter) return -1;
    }

    std::vector<CbCameraControlSpec> specs;
    FillAllControlSpecs(filter, specs);

    SafeRelease(filter);
    if (didCoInit) CoUninitialize();

    const int total = static_cast<int>(specs.size());
    const int copyCount = (total < maxCount) ? total : maxCount;
    std::memcpy(outSpecs, specs.data(), static_cast<size_t>(copyCount) * sizeof(CbCameraControlSpec));
    return copyCount;
}

CB_API int32_t cb_set_camera_control(
    int32_t deviceIndex,
    int32_t kind,
    int32_t propertyId,
    int32_t value,
    int32_t isAuto)
{
    if (deviceIndex < 0) return E_INVALIDARG;

    IBaseFilter* filter = nullptr;
    bool didCoInit = false;
    if (!TryGetActiveFilterForDevice(deviceIndex, &filter))
    {
        HRESULT hr = BindTemporaryFilter(deviceIndex, &filter, didCoInit);
        if (FAILED(hr) || !filter) return static_cast<int32_t>(hr);
    }

    HRESULT hr = ApplySingleControl(filter, kind, propertyId, value, isAuto);

    SafeRelease(filter);
    if (didCoInit) CoUninitialize();

    return static_cast<int32_t>(hr);
}

CB_API int32_t cb_get_audio_device_count()
{
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::vector<DeviceEntryInfo> audios;
    bool ok = EnumerateCategoryDevices(CLSID_AudioInputDeviceCategory, audios, nullptr);
    if (SUCCEEDED(hrCo)) CoUninitialize();
    return ok ? static_cast<int32_t>(audios.size()) : 0;
}

CB_API int32_t cb_get_audio_device_name(int32_t audioDeviceIndex, wchar_t* outName, int32_t maxChars)
{
    if (!outName || maxChars <= 0 || audioDeviceIndex < 0) return -1;
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::vector<DeviceEntryInfo> audios;
    bool ok = EnumerateCategoryDevices(CLSID_AudioInputDeviceCategory, audios, nullptr);
    if (SUCCEEDED(hrCo)) CoUninitialize();

    if (!ok || audioDeviceIndex >= static_cast<int32_t>(audios.size())) return -1;
    wcsncpy_s(outName, static_cast<size_t>(maxChars), audios[audioDeviceIndex].friendlyName.c_str(), _TRUNCATE);
    return static_cast<int32_t>(wcslen(outName));
}

CB_API int32_t cb_find_paired_audio_device(int32_t videoDeviceIndex)
{
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    int32_t paired = FindPairedAudioIndexInternal(videoDeviceIndex);
    if (SUCCEEDED(hrCo)) CoUninitialize();
    return paired;
}

CB_API int32_t cb_copy_latest_raw_frame_ex(
    uint8_t*  dstBuffer,
    int32_t   dstCapacity,
    int32_t*  outWidth,
    int32_t*  outHeight,
    int32_t*  outPixelFormat,
    uint32_t* outSubtypeFourcc,
    int32_t*  outBytesCopied)
{
    if (outBytesCopied) *outBytesCopied = 0;

    std::lock_guard<std::mutex> lock(g_state.mtx);
    if (outWidth) *outWidth = g_state.width;
    if (outHeight) *outHeight = g_state.height;
    if (outSubtypeFourcc) *outSubtypeFourcc = g_state.subtypeFourcc;
    if (outPixelFormat) *outPixelFormat = static_cast<int32_t>(ToPixelFormat(g_state.subtypeFourcc));

    const int dataBytes = static_cast<int>(g_state.latestFrame.size());
    if (dataBytes <= 0 || g_state.latestFrame.empty())
    {
        return 0;
    }

    if (!dstBuffer || dstCapacity < dataBytes)
    {
        return dataBytes;
    }

    std::memcpy(dstBuffer, g_state.latestFrame.data(), static_cast<size_t>(dataBytes));
    if (outBytesCopied) *outBytesCopied = dataBytes;
    return dataBytes;
}

    static HRESULT EncodeRawFrameToNv12(
        MfMp4EncoderContext* ctx,
        const uint8_t* rawPtr,
        size_t rawSize,
        int srcW,
        int srcH,
        uint32_t fcc,
        int64_t ptsHundredNs,
        int64_t durationHundredNs)
    {
        LARGE_INTEGER qpcFreq{}, t0{}, t1{}, t2{}, t3{};
        QueryPerformanceFrequency(&qpcFreq);
        QueryPerformanceCounter(&t0);

        if (!ctx || !rawPtr || rawSize == 0) return E_POINTER;
        if (!ctx->writingStarted || !ctx->sinkWriter) return E_UNEXPECTED;
        if (srcW != ctx->width || srcH != ctx->height) return E_INVALIDARG;

        const size_t w = static_cast<size_t>(srcW);
        const size_t h = static_cast<size_t>(srcH);
        const DWORD nv12Bytes = static_cast<DWORD>(w * h * 3 / 2);

        ComPtr<IMFMediaBuffer> buffer;
        HRESULT hr = MFCreateMemoryBuffer(nv12Bytes, &buffer);
        if (FAILED(hr)) return hr;

        BYTE* dst = nullptr;
        hr = buffer->Lock(&dst, nullptr, nullptr);
        if (FAILED(hr) || !dst) return FAILED(hr) ? hr : E_POINTER;

double frameDecMs = 0.0;
double frameYuvMs = 0.0;

        bool converted = false;
        if (fcc == 0x3231564E && rawSize >= w * h * 3 / 2) // NV12 Fast-Path
        {
            std::memcpy(dst, rawPtr, nv12Bytes);
            converted = true;
        }
        else if (fcc == 0x32595559 && rawSize >= w * h * 2) // YUY2
        {
            ConvertYuy2ToNv12Direct(rawPtr, srcW, srcH, dst);
            converted = true;
        }
        else if (fcc == 0x30323449 && rawSize >= w * h * 3 / 2) // I420
        {
            ConvertI420ToNv12Direct(rawPtr, srcW, srcH, dst);
            converted = true;
        }
        else if (fcc == 0xE436EB7E && rawSize >= w * h * 4) // RGB32/BGRA
        {
            ConvertBgraToNv12Direct(rawPtr, srcW, srcH, dst, ctx->activeSlotIndex);
            converted = true;
        }
        else if (IsMjpgFourcc(fcc)) // MJPG 専用レーン（バッファ再利用）
        {
            thread_local std::vector<uint8_t> tlsMjpgBgra;
            int decW = 0, decH = 0;
            if (DecodeMjpgToBgra(rawPtr, rawSize, srcW, srcH, tlsMjpgBgra, decW, decH, &frameDecMs) &&
                decW == srcW && decH == srcH &&
                tlsMjpgBgra.size() >= w * h * 4)
            {
                LARGE_INTEGER freq{}, y0{}, y1{};
                QueryPerformanceFrequency(&freq);
                QueryPerformanceCounter(&y0);
                ConvertBgraToNv12Direct(tlsMjpgBgra.data(), srcW, srcH, dst, ctx->activeSlotIndex);
                QueryPerformanceCounter(&y1);
                if (freq.QuadPart > 0)
                {
                    frameYuvMs = (y1.QuadPart - y0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
                }
                converted = true;
            }
        }

        buffer->Unlock();

        QueryPerformanceCounter(&t1);

        if (!converted)
        {
            return E_NOTIMPL;
        }

        hr = buffer->SetCurrentLength(nv12Bytes);

        ComPtr<IMFSample> sample;
        if (SUCCEEDED(hr)) hr = MFCreateSample(&sample);
        if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());

        const int64_t fallbackDur = std::max<int64_t>(
            1,
            std::llround((10'000'000.0 * static_cast<double>(ctx->videoFpsDen)) /
                        static_cast<double>(std::max(1, ctx->videoFpsNum))));
        const int64_t safeDur = (durationHundredNs > 0) ? durationHundredNs : fallbackDur;
        const int64_t safePts = (ctx->hasVideoPts && ptsHundredNs < ctx->lastVideoPts100ns)
            ? ctx->lastVideoPts100ns
            : std::max<int64_t>(0, ptsHundredNs);

        if (SUCCEEDED(hr)) hr = sample->SetSampleTime(safePts);
        if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(safeDur);

        const bool isFirstFrame = !ctx->hasFirstVideoFrameWritten;
        if (SUCCEEDED(hr)) hr = ctx->sinkWriter->WriteSample(ctx->videoStreamIndex, sample.Get());
        if (SUCCEEDED(hr) && isFirstFrame)
        {
            QueryPerformanceFrequency(&ctx->qpcFreq);
            QueryPerformanceCounter(&ctx->recordStartQpc);
            ctx->lastSyncLogQpc = ctx->recordStartQpc;
            ctx->hasRecordStartQpc = true;
            ctx->hasFirstVideoFrameWritten = true;
            ctx->lastLoggedBucket = 0;

            /*
            {
                std::lock_guard<std::mutex> alock(ctx->audioMtx);
                ctx->pcmQueue.clear();
            }
            */
           
            ctx->emittedAudioSamplesPerCh = 0;

            const uint32_t sampleRate = (ctx->audioSampleRate > 0)
                ? static_cast<uint32_t>(ctx->audioSampleRate)
                : kDefaultAudioSampleRate;
            const double audioPtsMs =
                (static_cast<double>(ctx->emittedAudioSamplesPerCh) * 1000.0) /
                static_cast<double>(sampleRate);

            char syncBuf[256];
            std::snprintf(syncBuf, sizeof(syncBuf),
                "[SYNC] stage=first_frame videoPtsMs=%.1f audioPtsMs=%.1f elapsedQpcMs=0.0 pcmQueueCount=0\n",
                safePts / 10000.0,
                audioPtsMs);
            OutputDebugStringA(syncBuf);
        }

        if (SUCCEEDED(hr))
        {
            ctx->lastVideoPts100ns = std::max(ctx->lastVideoPts100ns, safePts + safeDur);
            ctx->hasVideoPts = true;
        }
        QueryPerformanceCounter(&t2);

        if (SUCCEEDED(hr) && ctx->hasAudioStream)
        {
            FlushAudioSamplesUpToClock(ctx, false);
        }
        QueryPerformanceCounter(&t3);

        // 100フレームごとの平均時間とリング溢れ差分を出力
        static thread_local uint64_t s_cnt = 0;
        static thread_local double s_convMs = 0.0, s_decMs = 0.0, s_yuvMs = 0.0, s_writeMs = 0.0, s_audMs = 0.0;
        static thread_local bool s_hasPrevDrop = false;
        static thread_local uint64_t s_prevDrop = 0;
        static thread_local int32_t s_prevSlot = -999;

        const int32_t slotIndex = ctx->activeSlotIndex;
        if (s_prevSlot != slotIndex)
        {
            s_prevSlot = slotIndex;
            s_hasPrevDrop = false;
            s_cnt = 0;
            s_convMs = s_decMs = s_yuvMs = s_writeMs = s_audMs = 0.0;
        }

        const double invMs = (qpcFreq.QuadPart > 0) ? (1000.0 / static_cast<double>(qpcFreq.QuadPart)) : 0.0;
        s_convMs  += (t1.QuadPart - t0.QuadPart) * invMs;
        s_decMs   += frameDecMs;
        s_yuvMs   += frameYuvMs;
        s_writeMs += (t2.QuadPart - t1.QuadPart) * invMs;
        s_audMs   += (t3.QuadPart - t2.QuadPart) * invMs;

        if (++s_cnt >= 100)
        {
            uint64_t pushCnt = 0, popCnt = 0, dropCnt = 0;
            int32_t queuedCnt = 0;
            CaptureSlot* slot = GetSlot(slotIndex);
            if (slot)
            {
                slot->ringBuffer.GetStats(&pushCnt, &popCnt, &dropCnt, &queuedCnt);
            }
            else
            {
                g_ringBuffer.GetStats(&pushCnt, &popCnt, &dropCnt, &queuedCnt);
            }

            const uint64_t dropDelta = (s_hasPrevDrop && dropCnt >= s_prevDrop) ? (dropCnt - s_prevDrop) : 0;
            s_prevDrop = dropCnt;
            s_hasPrevDrop = true;

            const double denom = static_cast<double>(s_cnt);
            char buf[420];
            std::snprintf(buf, sizeof(buf),
                "[CB-EncPerf] slot=%d avg/frame (100f): conv=%.2fms (dec=%.2f yuv=%.2f) write=%.2fms audio=%.2fms total=%.2fms fcc=0x%08lX q=%d dropTotal=%llu (+%llu)\n",
                slotIndex,
                s_convMs / denom, s_decMs / denom, s_yuvMs / denom,
                s_writeMs / denom, s_audMs / denom,
                (s_convMs + s_writeMs + s_audMs) / denom,
                static_cast<unsigned long>(fcc),
                queuedCnt,
                static_cast<unsigned long long>(dropCnt),
                static_cast<unsigned long long>(dropDelta));
            OutputDebugStringA(buf);

            s_cnt = 0;
            s_convMs = s_decMs = s_yuvMs = s_writeMs = s_audMs = 0.0;
        }

        return hr;
    }

    CB_API int32_t cb_mf_encoder_write_latest_frame(
        void*   handle,
        int64_t ptsHundredNs,
        int64_t durationHundredNs)
    {
        auto* ctx = static_cast<MfMp4EncoderContext*>(handle);
        if (!ctx) return E_POINTER;

        int srcW = 0, srcH = 0;
        uint32_t fcc = 0;
        std::vector<uint8_t> rawCopy;
        {
            std::lock_guard<std::mutex> lock(g_state.mtx);
            srcW = g_state.width;
            srcH = g_state.height;
            fcc = g_state.subtypeFourcc;
            if (srcW <= 0 || srcH <= 0 || g_state.latestFrame.empty())
            {
                return S_FALSE;
            }
            rawCopy = g_state.latestFrame;
        }

        std::lock_guard<std::mutex> lock(ctx->mtx);
        ctx->activeSlotIndex = -1;
        return EncodeRawFrameToNv12(
            ctx,
            rawCopy.data(),
            rawCopy.size(),
            srcW,
            srcH,
            fcc,
            ptsHundredNs,
            durationHundredNs);
    }

    CB_API int32_t cb_mf_encoder_write_queued_frame(
        void*   handle,
        int64_t ptsHundredNs,
        int64_t durationHundredNs,
        int32_t* outHadQueuedFrame)
    {
        if (outHadQueuedFrame) *outHadQueuedFrame = 0;

        auto* ctx = static_cast<MfMp4EncoderContext*>(handle);
        if (!ctx) return E_POINTER;

        QueuedRawFrame popped;
        const bool gotFromQueue = g_ringBuffer.Pop(popped);
        const bool validPopped = gotFromQueue &&
            !popped.data.empty() &&
            popped.width > 0 &&
            popped.height > 0;

        std::lock_guard<std::mutex> lock(ctx->mtx);
        ctx->activeSlotIndex = -1;
        if (validPopped)
        {
            if (outHadQueuedFrame) *outHadQueuedFrame = 1;

            return EncodeRawFrameToNv12(
                ctx,
                popped.data.data(),
                popped.data.size(),
                popped.width,
                popped.height,
                popped.subtypeFourcc,
                ptsHundredNs,
                durationHundredNs);
        }

        // キューが空の場合は latestFrame（直前フレーム補間用）を使用
        int srcW = 0, srcH = 0;
        uint32_t fcc = 0;
        std::vector<uint8_t> latestCopy;
        {
            std::lock_guard<std::mutex> stateLock(g_state.mtx);
            srcW = g_state.width;
            srcH = g_state.height;
            fcc = g_state.subtypeFourcc;
            if (srcW <= 0 || srcH <= 0 || g_state.latestFrame.empty())
            {
                return S_FALSE;
            }
            latestCopy = g_state.latestFrame;
        }

        return EncodeRawFrameToNv12(
            ctx,
            latestCopy.data(),
            latestCopy.size(),
            srcW,
            srcH,
            fcc,
            ptsHundredNs,
            durationHundredNs);
    }

    CB_API int32_t cb_mf_encoder_write_queued_frame_ex(
        void*     handle,
        int64_t   ptsHundredNs,
        int64_t   durationHundredNs,
        int32_t*  outHadQueuedFrame,
        uint64_t* outSourceFrameCount,
        int64_t*  outSourceTimestamp)
    {
        if (outHadQueuedFrame)     *outHadQueuedFrame = 0;
        if (outSourceFrameCount) *outSourceFrameCount = 0;
        if (outSourceTimestamp)    *outSourceTimestamp = 0;

        auto* ctx = static_cast<MfMp4EncoderContext*>(handle);
        if (!ctx) return E_POINTER;

        QueuedRawFrame popped;
        const bool gotFromQueue = g_ringBuffer.Pop(popped);
        const uint64_t curFrameCount = g_state.frameCount.load(std::memory_order_relaxed);
        const int64_t curTs = g_state.lastTimestamp.load(std::memory_order_relaxed);

        const bool validPopped = gotFromQueue &&
            !popped.data.empty() &&
            popped.width > 0 &&
            popped.height > 0;

        {
            static std::atomic<int> s_qexDiag{0};
            if (s_qexDiag.fetch_add(1) < 10)
            {
                char diagBuf[256];
                std::snprintf(diagBuf, sizeof(diagBuf),
                    "[qex-diag] got=%d valid=%d empty=%d w=%d h=%d fcc=0x%08lX outPtr=%p\n",
                    gotFromQueue ? 1 : 0,
                    validPopped ? 1 : 0,
                    popped.data.empty() ? 1 : 0,
                    popped.width,
                    popped.height,
                    static_cast<unsigned long>(popped.subtypeFourcc),
                    static_cast<void*>(outHadQueuedFrame));
                OutputDebugStringA(diagBuf);
            }
        }

        std::lock_guard<std::mutex> lock(ctx->mtx);
        ctx->activeSlotIndex = -1;
        HRESULT encHr = E_FAIL;

        if (validPopped)
        {
            if (outHadQueuedFrame)     *outHadQueuedFrame = 1;
            if (outSourceFrameCount) *outSourceFrameCount = curFrameCount;
            if (outSourceTimestamp)    *outSourceTimestamp = popped.timestamp;

            encHr = EncodeRawFrameToNv12(
                ctx,
                popped.data.data(),
                popped.data.size(),
                popped.width,
                popped.height,
                popped.subtypeFourcc,
                ptsHundredNs,
                durationHundredNs);
        }
        else
        {
            if (outHadQueuedFrame) *outHadQueuedFrame = 0;

            int srcW = 0, srcH = 0;
            uint32_t fcc = 0;
            std::vector<uint8_t> latestCopy;
            {
                std::lock_guard<std::mutex> stateLock(g_state.mtx);
                srcW = g_state.width;
                srcH = g_state.height;
                fcc = g_state.subtypeFourcc;
                if (srcW <= 0 || srcH <= 0 || g_state.latestFrame.empty())
                {
                    return S_FALSE;
                }
                latestCopy = g_state.latestFrame;
            }

            if (outSourceFrameCount) *outSourceFrameCount = curFrameCount;
            if (outSourceTimestamp)    *outSourceTimestamp = curTs;

            encHr = EncodeRawFrameToNv12(
                ctx,
                latestCopy.data(),
                latestCopy.size(),
                srcW,
                srcH,
                fcc,
                ptsHundredNs,
                durationHundredNs);
        }

        return encHr;
    }


CB_API int32_t cb_get_ring_stats(
    uint64_t* outPushCount,
    uint64_t* outPopCount,
    uint64_t* outDroppedOnPush,
    int32_t*  outQueuedCount)
{
    g_ringBuffer.GetStats(outPushCount, outPopCount, outDroppedOnPush, outQueuedCount);
    return 0;
}

CB_API int32_t cb_get_audio_format_count(int32_t audioDeviceIndex)
{
    std::vector<CbAudioFormatInfo> list;
    if (!QueryAudioFormats(audioDeviceIndex, list))
    {
        return 0;
    }
    return static_cast<int32_t>(list.size());
}

CB_API int32_t cb_get_audio_formats(
    int32_t audioDeviceIndex,
    CbAudioFormatInfo* outFormats,
    int32_t maxCount)
{
    std::vector<CbAudioFormatInfo> list;
    if (!QueryAudioFormats(audioDeviceIndex, list))
    {
        return 0;
    }

    const int32_t total = static_cast<int32_t>(list.size());
    if (!outFormats || maxCount <= 0)
    {
        return total;
    }

    const int32_t copyCount = std::min(maxCount, total);
    std::memcpy(outFormats, list.data(), static_cast<size_t>(copyCount) * sizeof(CbAudioFormatInfo));
    return copyCount;
}

CB_API int32_t cb_mf_encoder_set_audio_format(
    void* handle,
    int32_t sampleRate,
    int32_t channels,
    int32_t bitsPerSample)
{
    if (handle == nullptr)
    {
        return -1;
    }
    if (sampleRate <= 0 || channels <= 0 || bitsPerSample <= 0)
    {
        return -2;
    }

    auto* encoder = static_cast<MfMp4EncoderContext*>(handle);
    std::lock_guard<std::mutex> lock(encoder->mtx);
    if (encoder->writingStarted) return E_UNEXPECTED;

    encoder->audioSampleRate = sampleRate;
    encoder->audioChannels = channels;
    encoder->audioBitrateBps = (channels == 1) ? 128000 : static_cast<int32_t>(kAudioBitrateBps);

    char audDbg[256];
    std::snprintf(audDbg, sizeof(audDbg),
        "[CB-AudioFmt] applied=%dHz/%dch/%dbit (AAC %d bps)\n",
        sampleRate, channels, bitsPerSample, encoder->audioBitrateBps);
    OutputDebugStringA(audDbg);
    return 0;
}

    CB_API uint32_t cb_get_available_encoders()
    {
        return ProbeAvailableEncodersMask();
    }

    CB_API int32_t cb_mf_encoder_set_engine(void* handle, int32_t engineKind)
    {
        auto* ctx = static_cast<MfMp4EncoderContext*>(handle);
        if (!ctx) return E_POINTER;

        std::lock_guard<std::mutex> lock(ctx->mtx);
        if (ctx->writingStarted) return E_UNEXPECTED;
        ctx->encoderEngine = engineKind;
        return S_OK;
    }


CB_API int32_t cb_start_capture_slot(int32_t slotIndex, const CbStartOptions* options)
{
    CaptureSlot* slot = GetSlot(slotIndex);
    if (!slot || !options) return E_POINTER;

    CbStartOptions opt = *options;
    if (opt.retryCount < 0) opt.retryCount = 0;
    if (opt.retryDelayMs < 0) opt.retryDelayMs = 200;

    StopAndCleanupSlot(slot);

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        std::lock_guard<std::mutex> lock(slot->state.mtx);
        slot->lastOptions = opt;
        slot->hasLastOptions = true;
        slot->lastCoInitHr = hrCo;
    }

    int lastErr = E_FAIL;
    for (int attempt = 0; attempt <= opt.retryCount; ++attempt)
    {
        if (attempt > 0)
        {
            IGraphBuilder* graph = nullptr;
            ICaptureGraphBuilder2* builder = nullptr;
            IMediaControl* control = nullptr;
            IBaseFilter* capFilter = nullptr;
            SampleSinkPin* sinkPin = nullptr;
            IPin* capOutPin = nullptr;
            {
                std::lock_guard<std::mutex> lock(slot->state.mtx);
                graph = slot->state.graph;
                builder = slot->state.builder;
                control = slot->state.control;
                capFilter = slot->state.capFilter;
                sinkPin = slot->state.sinkPin;
                capOutPin = slot->state.capOutPin;
                slot->state.graph = nullptr;
                slot->state.builder = nullptr;
                slot->state.control = nullptr;
                slot->state.capFilter = nullptr;
                slot->state.sinkPin = nullptr;
                slot->state.capOutPin = nullptr;
            }
            ReleaseGraphHandles(graph, builder, control, capFilter, sinkPin, capOutPin);
            Sleep(static_cast<DWORD>(opt.retryDelayMs));
        }

        lastErr = TryStartSlotOnce(slot, opt);
        if (lastErr == 0)
        {
            return 0;
        }
    }

    StopAndCleanupSlot(slot);
    return lastErr;
}

    CB_API void cb_stop_capture_slot(int32_t slotIndex)
    {
        CaptureSlot* slot = GetSlot(slotIndex);
        if (!slot) return;
        StopAndCleanupSlot(slot);
    }

    CB_API int32_t cb_get_stream_info_slot(int32_t slotIndex, CbStreamInfo* outInfo)
    {
        CaptureSlot* slot = GetSlot(slotIndex);
        if (!slot || !outInfo) return -1;

        std::lock_guard<std::mutex> lock(slot->state.mtx);
        outInfo->isRunning = (slot->state.control != nullptr) ? 1 : 0;
        outInfo->width = slot->state.width;
        outInfo->height = slot->state.height;
        outInfo->stride = ComputeStride(slot->state.width, slot->state.subtypeFourcc);
        outInfo->fps = slot->lastOptions.targetFps;
        outInfo->subtypeFourcc = slot->state.subtypeFourcc;
        outInfo->pixelFormat = ToPixelFormat(slot->state.subtypeFourcc);
        outInfo->frameCount = slot->state.frameCount.load(std::memory_order_relaxed);
        outInfo->lastTimestamp = slot->state.lastTimestamp.load(std::memory_order_relaxed);
        outInfo->latestRawBytes = static_cast<int32_t>(slot->state.latestFrame.size());
        return 0;
    }

    CB_API int32_t cb_copy_latest_bgra_frame_slot(
        int32_t  slotIndex,
        uint8_t* dstBuffer,
        int32_t  dstCapacity,
        int32_t* outWidth,
        int32_t* outHeight,
        int32_t* outBytesCopied)
    {
        if (outBytesCopied) *outBytesCopied = 0;
        CaptureSlot* slot = GetSlot(slotIndex);
        if (!slot) return -1;

        int w = 0, h = 0;
        uint32_t fcc = 0;
        std::vector<uint8_t> tmpRaw;
        {
            std::lock_guard<std::mutex> lock(slot->state.mtx);
            w = slot->state.width;
            h = slot->state.height;
            fcc = slot->state.subtypeFourcc;
            if (w <= 0 || h <= 0 || slot->state.latestFrame.empty()) return 0;
            tmpRaw = slot->state.latestFrame;
        }

        if (outWidth) *outWidth = w;
        if (outHeight) *outHeight = h;

        const int reqBytes = w * h * 4;
        if (!dstBuffer || dstCapacity < reqBytes)
        {
            return reqBytes;
        }

        // 既存の NV12/YUY2/I420/MJPG -> BGRA 変換ロジックをそのまま適用
        auto clampB = [](int v) -> uint8_t {
            return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
        };
        auto yuvToBgra = [&](int yVal, int uVal, int vVal) -> uint32_t {
            const int c = (yVal - 16) > 0 ? (yVal - 16) : 0;
            const int d = uVal - 128;
            const int e = vVal - 128;
            const uint32_t r = clampB((298 * c + 409 * e + 128) >> 8);
            const uint32_t g = clampB((298 * c - 100 * d - 208 * e + 128) >> 8);
            const uint32_t b = clampB((298 * c + 516 * d + 128) >> 8);
            return (0xFFu << 24) | (r << 16) | (g << 8) | b;
        };

        auto* dst32 = reinterpret_cast<uint32_t*>(dstBuffer);
        const size_t rawLen = tmpRaw.size();

        if (fcc == 0x3231564E && rawLen >= static_cast<size_t>(w) * h * 3 / 2)
        {
            const uint8_t* yPlane = tmpRaw.data();
            const uint8_t* uvPlane = yPlane + static_cast<size_t>(w) * h;
            for (int y = 0; y < h; ++y)
            {
                const uint8_t* yRow = yPlane + static_cast<size_t>(y) * w;
                const uint8_t* uvRow = uvPlane + (static_cast<size_t>(y) / 2) * w;
                uint32_t* dRow = dst32 + static_cast<size_t>(y) * w;
                for (int x = 0; x < w; ++x)
                {
                    const size_t uvIdx = static_cast<size_t>(x & ~1);
                    dRow[x] = yuvToBgra(yRow[x], uvRow[uvIdx], uvRow[uvIdx + 1]);
                }
            }
        }
        else if (fcc == 0x32595559 && rawLen >= static_cast<size_t>(w) * h * 2)
        {
            for (int y = 0; y < h; ++y)
            {
                const uint8_t* sRow = tmpRaw.data() + static_cast<size_t>(y) * w * 2;
                uint32_t* dRow = dst32 + static_cast<size_t>(y) * w;
                for (int x = 0; x + 1 < w; x += 2)
                {
                    const size_t i = static_cast<size_t>(x) * 2;
                    dRow[x + 0] = yuvToBgra(sRow[i + 0], sRow[i + 1], sRow[i + 3]);
                    dRow[x + 1] = yuvToBgra(sRow[i + 2], sRow[i + 1], sRow[i + 3]);
                }
            }
        }
        else if (fcc == 0x30323449 && rawLen >= static_cast<size_t>(w) * h * 3 / 2)
        {
            const size_t ySize = static_cast<size_t>(w) * h;
            const size_t uvW = static_cast<size_t>(w) / 2;
            const uint8_t* yPlane = tmpRaw.data();
            const uint8_t* uPlane = yPlane + ySize;
            const uint8_t* vPlane = uPlane + uvW * (static_cast<size_t>(h) / 2);
            for (int y = 0; y < h; ++y)
            {
                const uint8_t* yRow = yPlane + static_cast<size_t>(y) * w;
                const uint8_t* uRow = uPlane + (static_cast<size_t>(y) / 2) * uvW;
                const uint8_t* vRow = vPlane + (static_cast<size_t>(y) / 2) * uvW;
                uint32_t* dRow = dst32 + static_cast<size_t>(y) * w;
                for (int x = 0; x < w; ++x)
                {
                    const size_t cx = static_cast<size_t>(x) / 2;
                    dRow[x] = yuvToBgra(yRow[x], uRow[cx], vRow[cx]);
                }
            }
        }
        else if (IsMjpgFourcc(fcc))
        {
            std::vector<uint8_t> decodedBgra;
            int decW = 0, decH = 0;
            if (!DecodeMjpgToBgra(tmpRaw.data(), rawLen, w, h, decodedBgra, decW, decH) ||
                decW != w || decH != h || decodedBgra.size() < static_cast<size_t>(reqBytes))
            {
                return -1;
            }
            std::memcpy(dstBuffer, decodedBgra.data(), static_cast<size_t>(reqBytes));
        }
        else
        {
            return -1;
        }

        if (outBytesCopied) *outBytesCopied = reqBytes;
        return reqBytes;
    }


    CB_API int32_t cb_get_slot_video_config(
        int32_t slotIndex,
        int32_t* width,
        int32_t* height,
        int32_t* fpsNum,
        int32_t* fpsDen,
        int32_t* isBgra)
    {
        CaptureSlot* slot = GetSlot(slotIndex);
        if (!slot) return E_INVALIDARG;

        std::lock_guard<std::mutex> lock(slot->state.mtx);
        if (width)  *width  = slot->state.width;
        if (height) *height = slot->state.height;

        const double fps = slot->lastOptions.targetFps > 0.0 ? slot->lastOptions.targetFps : 30.0;
        if (fpsNum) *fpsNum = static_cast<int32_t>(std::llround(fps * 1000.0));
        if (fpsDen) *fpsDen = 1000;
        if (isBgra) *isBgra = (slot->state.subtypeFourcc == 0xE436EB7E) ? 1 : 0;

        return (slot->state.width > 0 && slot->state.height > 0) ? S_OK : E_FAIL;
    }


    CB_API int32_t cb_mf_encoder_write_queued_frame_slot(
        void*     encoderHandle,
        int32_t   slotIndex,
        int64_t   pts100ns,
        int64_t   duration100ns,
        int32_t*  outHadQueuedFrame,
        uint64_t* outSourceFrameCount,
        int64_t*  outSourceTimestampHundredNs)
    {
        if (outHadQueuedFrame)           *outHadQueuedFrame = 0;
        if (outSourceFrameCount)         *outSourceFrameCount = 0;
        if (outSourceTimestampHundredNs) *outSourceTimestampHundredNs = 0;

        auto* ctx = static_cast<MfMp4EncoderContext*>(encoderHandle);
        CaptureSlot* slot = GetSlot(slotIndex);
        if (!ctx || !slot) return E_INVALIDARG;

        QueuedRawFrame popped;
        const bool gotFromQueue = slot->ringBuffer.Pop(popped);
        const uint64_t curFrameCount = slot->state.frameCount.load(std::memory_order_relaxed);
        const int64_t curTs = slot->state.lastTimestamp.load(std::memory_order_relaxed);

        const bool validPopped = gotFromQueue &&
            !popped.data.empty() &&
            popped.width > 0 &&
            popped.height > 0;

        std::lock_guard<std::mutex> lock(ctx->mtx);

        if (!validPopped)
        {
            ctx->dupStreak++;
            if (ctx->dupStreak > ctx->maxDupStreak)
                ctx->maxDupStreak = ctx->dupStreak;
            if (ctx->dupStreak == 3)
            {
                ctx->dupBurstEvents++;
                char b[192];
                std::snprintf(b, sizeof(b),
                    "[DUP-BURST] slot=%d videoPtsMs=%.1f q=%d\n",
                    slotIndex, pts100ns / 10000.0, 0);
                OutputDebugStringA(b);
            }
        }
        else
        {
            ctx->dupStreak = 0;
        }

        ctx->activeSlotIndex = slotIndex;
        if (validPopped)
        {
            if (outHadQueuedFrame)           *outHadQueuedFrame = 1;
            if (outSourceFrameCount)         *outSourceFrameCount = popped.frameCount;
            if (outSourceTimestampHundredNs) *outSourceTimestampHundredNs = popped.timestamp;

            return EncodeRawFrameToNv12(
                ctx,
                popped.data.data(),
                popped.data.size(),
                popped.width,
                popped.height,
                popped.subtypeFourcc,
                pts100ns,
                duration100ns);
        }

        int srcW = 0, srcH = 0;
        uint32_t fcc = 0;
        std::vector<uint8_t> latestCopy;
        {
            std::lock_guard<std::mutex> stateLock(slot->state.mtx);
            srcW = slot->state.width;
            srcH = slot->state.height;
            fcc = slot->state.subtypeFourcc;
            if (srcW <= 0 || srcH <= 0 || slot->state.latestFrame.empty())
            {
                return S_FALSE;
            }
            latestCopy = slot->state.latestFrame;
        }

        if (outSourceFrameCount)         *outSourceFrameCount = curFrameCount;
        if (outSourceTimestampHundredNs) *outSourceTimestampHundredNs = curTs;

        return EncodeRawFrameToNv12(
            ctx,
            latestCopy.data(),
            latestCopy.size(),
            srcW,
            srcH,
            fcc,
            pts100ns,
            duration100ns);
    }

    CB_API int32_t cb_get_ring_stats_slot(
        int32_t   slotIndex,
        uint64_t* outPushCount,
        uint64_t* outPopCount,
        uint64_t* outDroppedOnPush,
        int32_t*  outQueuedCount)
    {
        if (outPushCount)     *outPushCount = 0;
        if (outPopCount)      *outPopCount = 0;
        if (outDroppedOnPush) *outDroppedOnPush = 0;
        if (outQueuedCount)   *outQueuedCount = 0;

        CaptureSlot* slot = GetSlot(slotIndex);
        if (!slot) return -1;

        slot->ringBuffer.GetStats(outPushCount, outPopCount, outDroppedOnPush, outQueuedCount);
        return 0;
    }

    CB_API int32_t cb_mf_encoder_reset_clock(void* handle, int32_t slotIndex = -1)
    {
        auto* ctx = static_cast<MfMp4EncoderContext*>(handle);
        if (!ctx) return E_POINTER;

        std::lock_guard<std::mutex> lock(ctx->mtx);
        const int32_t targetSlot = (slotIndex >= 0) ? slotIndex : ctx->activeSlotIndex;
        if (CaptureSlot* slot = GetSlot(targetSlot))
        {
            slot->ringBuffer.ResetStatsAndClear();
        }
        else
        {
            g_ringBuffer.ResetStatsAndClear();
        }

        QueryPerformanceFrequency(&ctx->qpcFreq);
        QueryPerformanceCounter(&ctx->recordStartQpc);
        ctx->lastSyncLogQpc = ctx->recordStartQpc;
        ctx->hasRecordStartQpc = true;
        ctx->lastVideoPts100ns = 0;
        ctx->hasVideoPts = false;
        ctx->hasFirstVideoFrameWritten = false;
        ctx->lastLoggedBucket = 0;

        {
            std::lock_guard<std::mutex> alock(ctx->audioMtx);
            ctx->pcmQueue.clear();
        }
        ctx->emittedAudioSamplesPerCh = 0;

        ctx->acceptAudioPcm.store(ctx->hasAudioStream, std::memory_order_release);
        return S_OK;
    }

    CB_API int32_t cb_mf_encoder_set_audio_bitrate(void* handle, int32_t bitsPerSecond)
    {
        auto* ctx = static_cast<MfMp4EncoderContext*>(handle);
        if (!ctx) return E_POINTER;
        if (bitsPerSecond <= 0) return E_INVALIDARG;

        std::lock_guard<std::mutex> lock(ctx->mtx);
        if (ctx->writingStarted) return E_UNEXPECTED;
        ctx->audioBitrateBps = bitsPerSecond;
        return S_OK;
    }

    CB_API int32_t cb_mf_encoder_prestart_audio_slot(void* encoderHandle, int32_t slotIndex)
    {
        if (slotIndex < 0 || slotIndex >= kCaptureSlotCount) return E_INVALIDARG;
        auto* ctx = static_cast<MfEncoderContext*>(encoderHandle);
        if (!ctx) return E_POINTER;
        std::lock_guard<std::mutex> lock(ctx->mtx);
        ctx->activeSlotIndex = slotIndex;
        return PrestartAudioGraphForSlot(ctx);
    }
    

} // extern "C"

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
    if (ul_reason_for_call == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(hModule);
    }
    else if (ul_reason_for_call == DLL_PROCESS_DETACH && lpReserved == nullptr)
    {
        ShutdownNv12WorkerPool();
    }
    return TRUE;
}
