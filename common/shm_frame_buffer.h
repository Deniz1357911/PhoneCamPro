#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>

namespace phonecam {

// CLSID for PhoneCamSource COM server (Windows 11 Media Foundation System Camera)
// {7B4E3C21-9A62-4F88-B5E1-2D8F91C4A703}
static constexpr wchar_t kPhoneCamClsidStr[] = L"{7B4E3C21-9A62-4F88-B5E1-2D8F91C4A703}";
static constexpr GUID CLSID_PhoneCamSource = {
    0x7b4e3c21, 0x9a62, 0x4f88, { 0xb5, 0xe1, 0x2d, 0x8f, 0x91, 0xc4, 0xa7, 0x03 }
};

// Shared file path accessible across Session 1 (User App) and Session 0 (Windows FrameServer LocalService).
// File-backed unnamed memory mapping shares physical cache pages in RAM with zero SeCreateGlobalPrivilege required.
static constexpr wchar_t kShmDirPath[]  = L"C:\\ProgramData\\PhoneCamPro";
static constexpr wchar_t kShmFilePath[] = L"C:\\ProgramData\\PhoneCamPro\\framebuf.shm";

static constexpr uint32_t kShmMagic   = 0x50435348; // "PCSH"
static constexpr uint32_t kShmVersion = 1;
static constexpr uint32_t kSlotCount  = 3;

// Supports up to 4096x2160 NV12 (~13.27 MB); 16 MB per slot gives generous headroom + alignment.
static constexpr uint32_t kMaxFrameBytes = 16u * 1024u * 1024u;
static constexpr uint32_t kHeaderBytes   = 4096u;
static constexpr uint64_t kTotalShmBytes =
    static_cast<uint64_t>(kHeaderBytes) + static_cast<uint64_t>(kSlotCount) * kMaxFrameBytes;

struct alignas(64) FrameSlotMeta {
    std::atomic<uint64_t> seq;          // Odd = write in progress, Even = stable frame
    uint32_t width;
    uint32_t height;
    uint32_t stride;                    // Tightly packed NV12 stride (== width)
    uint32_t dataSize;                  // width * height * 3 / 2
    uint32_t fps;
    uint32_t reserved;
    int64_t  timestamp100ns;            // MF system time or capture pts
};

struct alignas(64) ShmHeader {
    uint32_t magic;
    uint32_t version;
    std::atomic<uint32_t> activeSlot;   // Index [0..kSlotCount-1] of most recently completed slot
    std::atomic<uint64_t> frameCounter; // Incremented on every published frame
    std::atomic<uint64_t> producerPid;  // PID of active PhoneCamPro.exe
    std::atomic<int64_t>  lastHeartbeatMs;
    std::atomic<uint32_t> targetWidth;  // Preferred / active stream width
    std::atomic<uint32_t> targetHeight; // Preferred / active stream height
    std::atomic<uint32_t> targetFps;    // Preferred / active stream fps
    std::atomic<uint32_t> connected;    // 1 if phone is actively streaming, 0 otherwise
    FrameSlotMeta slots[kSlotCount];
};

static_assert(sizeof(ShmHeader) <= kHeaderBytes, "ShmHeader exceeds kHeaderBytes");

inline uint8_t* GetSlotDataPtr(void* baseView, uint32_t slotIndex) {
    return static_cast<uint8_t*>(baseView) + kHeaderBytes +
           static_cast<size_t>(slotIndex % kSlotCount) * kMaxFrameBytes;
}

inline const uint8_t* GetSlotDataPtrConst(const void* baseView, uint32_t slotIndex) {
    return static_cast<const uint8_t*>(baseView) + kHeaderBytes +
           static_cast<size_t>(slotIndex % kSlotCount) * kMaxFrameBytes;
}

// Writer used by PhoneCamPro.exe
class ShmFrameWriter {
public:
    ShmFrameWriter() = default;
    ~ShmFrameWriter() { Close(); }

    ShmFrameWriter(const ShmFrameWriter&) = delete;
    ShmFrameWriter& operator=(const ShmFrameWriter&) = delete;

    bool Open() {
        Close();
        CreateDirectoryW(kShmDirPath, nullptr);

        m_file = CreateFileW(
            kShmFilePath,
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_ALWAYS,
            FILE_ATTRIBUTE_TEMPORARY,
            nullptr);
        if (m_file == INVALID_HANDLE_VALUE) {
            return false;
        }

        LARGE_INTEGER size{};
        size.QuadPart = static_cast<LONGLONG>(kTotalShmBytes);
        if (!SetFilePointerEx(m_file, size, nullptr, FILE_BEGIN) || !SetEndOfFile(m_file)) {
            Close();
            return false;
        }

        m_mapping = CreateFileMappingW(
            m_file,
            nullptr,
            PAGE_READWRITE,
            static_cast<DWORD>(kTotalShmBytes >> 32),
            static_cast<DWORD>(kTotalShmBytes & 0xFFFFFFFFu),
            nullptr);
        if (!m_mapping) {
            Close();
            return false;
        }

        m_view = MapViewOfFile(m_mapping, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(kTotalShmBytes));
        if (!m_view) {
            Close();
            return false;
        }

        auto* hdr = Header();
        if (hdr->magic != kShmMagic || hdr->version != kShmVersion) {
            std::memset(m_view, 0, kHeaderBytes);
            hdr->magic = kShmMagic;
            hdr->version = kShmVersion;
        }
        hdr->producerPid.store(GetCurrentProcessId(), std::memory_order_release);
        hdr->lastHeartbeatMs.store(static_cast<int64_t>(GetTickCount64()), std::memory_order_release);
        return true;
    }

    void Close() {
        if (m_view) {
            auto* hdr = Header();
            if (hdr->magic == kShmMagic && hdr->producerPid.load(std::memory_order_relaxed) == GetCurrentProcessId()) {
                hdr->connected.store(0, std::memory_order_release);
            }
            UnmapViewOfFile(m_view);
            m_view = nullptr;
        }
        if (m_mapping) {
            CloseHandle(m_mapping);
            m_mapping = nullptr;
        }
        if (m_file != INVALID_HANDLE_VALUE) {
            CloseHandle(m_file);
            m_file = INVALID_HANDLE_VALUE;
        }
    }

    bool IsOpen() const { return m_view != nullptr; }

    void SetConnected(bool connected, uint32_t width = 0, uint32_t height = 0, uint32_t fps = 0) {
        if (!m_view) return;
        auto* hdr = Header();
        if (width > 0 && height > 0) {
            hdr->targetWidth.store(width, std::memory_order_relaxed);
            hdr->targetHeight.store(height, std::memory_order_relaxed);
        }
        if (fps > 0) {
            hdr->targetFps.store(fps, std::memory_order_relaxed);
        }
        hdr->connected.store(connected ? 1u : 0u, std::memory_order_release);
        hdr->lastHeartbeatMs.store(static_cast<int64_t>(GetTickCount64()), std::memory_order_release);
    }

    void Heartbeat() {
        if (!m_view) return;
        Header()->lastHeartbeatMs.store(static_cast<int64_t>(GetTickCount64()), std::memory_order_release);
    }

    // Publish a tightly-packed NV12 frame (or strided Y + UV planes)
    bool PublishNV12(
        const uint8_t* yPlane, uint32_t yStride,
        const uint8_t* uvPlane, uint32_t uvStride,
        uint32_t width, uint32_t height, uint32_t fps, int64_t timestamp100ns)
    {
        if (!m_view || !yPlane || !uvPlane || width == 0 || height == 0) return false;
        const uint32_t ySize  = width * height;
        const uint32_t uvSize = width * (height / 2);
        const uint32_t total  = ySize + uvSize;
        if (total > kMaxFrameBytes) return false;

        auto* hdr = Header();
        uint32_t nextSlot = (hdr->activeSlot.load(std::memory_order_relaxed) + 1u) % kSlotCount;
        FrameSlotMeta& meta = hdr->slots[nextSlot];

        // Begin seqlock write (odd sequence number)
        uint64_t seq = meta.seq.load(std::memory_order_relaxed);
        if (seq & 1u) ++seq;
        meta.seq.store(seq + 1u, std::memory_order_release);

        uint8_t* dst = GetSlotDataPtr(m_view, nextSlot);
        if (yStride == width) {
            std::memcpy(dst, yPlane, ySize);
        } else {
            for (uint32_t r = 0; r < height; ++r) {
                std::memcpy(dst + static_cast<size_t>(r) * width,
                            yPlane + static_cast<size_t>(r) * yStride,
                            width);
            }
        }

        uint8_t* dstUv = dst + ySize;
        const uint32_t uvRows = height / 2;
        if (uvStride == width) {
            std::memcpy(dstUv, uvPlane, uvSize);
        } else {
            for (uint32_t r = 0; r < uvRows; ++r) {
                std::memcpy(dstUv + static_cast<size_t>(r) * width,
                            uvPlane + static_cast<size_t>(r) * uvStride,
                            width);
            }
        }

        meta.width          = width;
        meta.height         = height;
        meta.stride         = width;
        meta.dataSize       = total;
        meta.fps            = fps;
        meta.timestamp100ns = timestamp100ns;

        // Finish seqlock write (even sequence number)
        meta.seq.store(seq + 2u, std::memory_order_release);

        hdr->targetWidth.store(width, std::memory_order_relaxed);
        hdr->targetHeight.store(height, std::memory_order_relaxed);
        hdr->targetFps.store(fps, std::memory_order_relaxed);
        hdr->connected.store(1u, std::memory_order_relaxed);
        hdr->lastHeartbeatMs.store(static_cast<int64_t>(GetTickCount64()), std::memory_order_relaxed);
        hdr->activeSlot.store(nextSlot, std::memory_order_release);
        hdr->frameCounter.fetch_add(1u, std::memory_order_release);
        return true;
    }

private:
    ShmHeader* Header() { return static_cast<ShmHeader*>(m_view); }

    HANDLE m_file    = INVALID_HANDLE_VALUE;
    HANDLE m_mapping = nullptr;
    void*  m_view    = nullptr;
};

// Read-only reader used by PhoneCamSource.dll inside Windows FrameServer (Session 0 / LocalService)
class ShmFrameReader {
public:
    ShmFrameReader() = default;
    ~ShmFrameReader() { Close(); }

    ShmFrameReader(const ShmFrameReader&) = delete;
    ShmFrameReader& operator=(const ShmFrameReader&) = delete;

    bool TryOpen() {
        if (m_view) return true;

        m_file = CreateFileW(
            kShmFilePath,
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (m_file == INVALID_HANDLE_VALUE) {
            return false;
        }

        LARGE_INTEGER fsize{};
        if (!GetFileSizeEx(m_file, &fsize) || static_cast<uint64_t>(fsize.QuadPart) < kTotalShmBytes) {
            Close();
            return false;
        }

        m_mapping = CreateFileMappingW(m_file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!m_mapping) {
            Close();
            return false;
        }

        m_view = MapViewOfFile(m_mapping, FILE_MAP_READ, 0, 0, static_cast<SIZE_T>(kTotalShmBytes));
        if (!m_view) {
            Close();
            return false;
        }

        const auto* hdr = Header();
        if (hdr->magic != kShmMagic || hdr->version != kShmVersion) {
            Close();
            return false;
        }
        return true;
    }

    void Close() {
        if (m_view) {
            UnmapViewOfFile(m_view);
            m_view = nullptr;
        }
        if (m_mapping) {
            CloseHandle(m_mapping);
            m_mapping = nullptr;
        }
        if (m_file != INVALID_HANDLE_VALUE) {
            CloseHandle(m_file);
            m_file = INVALID_HANDLE_VALUE;
        }
    }

    bool IsOpen() const { return m_view != nullptr; }

    struct ReadResult {
        bool     valid = false;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t fps = 0;
        uint64_t frameCounter = 0;
        int64_t  timestamp100ns = 0;
    };

    // Safely reads the latest NV12 frame into caller-supplied buffer (retry up to 3 times on concurrent write)
    ReadResult ReadLatestNV12(uint8_t* dstBuffer, uint32_t dstCapacity) {
        ReadResult res{};
        if (!m_view && !TryOpen()) {
            return res;
        }

        const auto* hdr = Header();
        if (hdr->magic != kShmMagic || hdr->version != kShmVersion) {
            return res;
        }

        // Check producer liveliness (heartbeat within 3 seconds)
        const uint32_t isConnected = hdr->connected.load(std::memory_order_acquire);
        const int64_t  lastHb      = hdr->lastHeartbeatMs.load(std::memory_order_relaxed);
        const int64_t  nowMs       = static_cast<int64_t>(GetTickCount64());
        if (!isConnected || (nowMs - lastHb) > 3000) {
            return res;
        }

        const uint64_t fc = hdr->frameCounter.load(std::memory_order_acquire);
        if (fc == 0) {
            return res;
        }

        for (int attempt = 0; attempt < 3; ++attempt) {
            const uint32_t slot = hdr->activeSlot.load(std::memory_order_acquire) % kSlotCount;
            const FrameSlotMeta& meta = hdr->slots[slot];

            const uint64_t seq1 = meta.seq.load(std::memory_order_acquire);
            if (seq1 == 0 || (seq1 & 1u)) {
                continue; // Write in progress
            }

            const uint32_t w    = meta.width;
            const uint32_t h    = meta.height;
            const uint32_t size = meta.dataSize;
            const uint32_t fps  = meta.fps;
            const int64_t  ts   = meta.timestamp100ns;

            if (w == 0 || h == 0 || size == 0 || size > kMaxFrameBytes || size > dstCapacity) {
                return res;
            }

            const uint8_t* src = GetSlotDataPtrConst(m_view, slot);
            std::memcpy(dstBuffer, src, size);

            std::atomic_thread_fence(std::memory_order_acquire);
            const uint64_t seq2 = meta.seq.load(std::memory_order_acquire);
            if (seq1 == seq2) {
                res.valid          = true;
                res.width          = w;
                res.height         = h;
                res.fps            = fps;
                res.frameCounter   = fc;
                res.timestamp100ns = ts;
                return res;
            }
        }
        return res;
    }

private:
    const ShmHeader* Header() const { return static_cast<const ShmHeader*>(m_view); }

    HANDLE      m_file    = INVALID_HANDLE_VALUE;
    HANDLE      m_mapping = nullptr;
    const void* m_view    = nullptr;
};

} // namespace phonecam
