#include "ShmWriter.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <atomic>
#include <cstring>
#include <utility>

namespace lcdfusion_wpe
{

namespace
{
std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}
} // namespace

ShmWriter::~ShmWriter() { Close(); }

bool ShmWriter::Open(const std::string& shmNameUtf8, uint32_t width, uint32_t height,
                     std::string& outError) {
    Close();

    if (shmNameUtf8.empty() || width == 0 || height == 0) {
        outError = "Invalid shared memory arguments";
        return false;
    }

    const std::size_t stride     = static_cast<std::size_t>(width) * 4u;
    const std::size_t slotBytes  = stride * static_cast<std::size_t>(height);
    const std::size_t totalBytes = sizeof(ShmHeader) + slotBytes * 2u;

    std::wstring wideName = Utf8ToWide(shmNameUtf8);
    HANDLE       hMap     = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, wideName.c_str());
    if (hMap == nullptr) {
        outError = "OpenFileMappingW failed (err=" + std::to_string(GetLastError()) + "): " + shmNameUtf8;
        return false;
    }

    void* view = MapViewOfFile(hMap, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, totalBytes);
    if (view == nullptr) {
        DWORD err = GetLastError();
        CloseHandle(hMap);
        outError = "MapViewOfFile failed (err=" + std::to_string(err) + ")";
        return false;
    }

    m_mapping        = hMap;
    m_view           = static_cast<uint8_t*>(view);
    m_totalBytes     = totalBytes;
    m_width          = width;
    m_height         = height;
    m_stride         = static_cast<uint32_t>(stride);
    m_activeSlot     = 0;
    m_pendingSlot    = 0;
    m_hasPendingSlot = false;
    m_frameSeq       = 0;

    auto* hdr = reinterpret_cast<ShmHeader*>(m_view);
    std::atomic_ref<uint32_t>(hdr->version).store(kShmVersion, std::memory_order_relaxed);
    std::atomic_ref<uint32_t>(hdr->width).store(m_width, std::memory_order_relaxed);
    std::atomic_ref<uint32_t>(hdr->height).store(m_height, std::memory_order_relaxed);
    std::atomic_ref<uint32_t>(hdr->stride).store(m_stride, std::memory_order_relaxed);
    std::atomic_ref<uint32_t>(hdr->activeSlot).store(0u, std::memory_order_relaxed);
    std::atomic_ref<uint64_t>(hdr->frameSeq).store(0u, std::memory_order_relaxed);
    std::atomic_ref<uint32_t>(hdr->state).store(kShmStateInit, std::memory_order_relaxed);
    // Publish magic last with release semantics so polling readers observe initialized metadata.
    std::atomic_ref<uint32_t>(hdr->magic).store(kShmMagic, std::memory_order_release);
    return true;
}

void ShmWriter::Close() {
    if (m_view != nullptr) {
        UnmapViewOfFile(m_view);
        m_view = nullptr;
    }
    if (m_mapping != nullptr) {
        CloseHandle(static_cast<HANDLE>(m_mapping));
        m_mapping = nullptr;
    }
    m_totalBytes     = 0;
    m_width          = 0;
    m_height         = 0;
    m_stride         = 0;
    m_activeSlot     = 0;
    m_pendingSlot    = 0;
    m_hasPendingSlot = false;
    m_frameSeq       = 0;
}

void ShmWriter::Swap(ShmWriter& other) noexcept {
    std::swap(m_mapping, other.m_mapping);
    std::swap(m_view, other.m_view);
    std::swap(m_totalBytes, other.m_totalBytes);
    std::swap(m_width, other.m_width);
    std::swap(m_height, other.m_height);
    std::swap(m_stride, other.m_stride);
    std::swap(m_activeSlot, other.m_activeSlot);
    std::swap(m_pendingSlot, other.m_pendingSlot);
    std::swap(m_hasPendingSlot, other.m_hasPendingSlot);
    std::swap(m_frameSeq, other.m_frameSeq);
}

void ShmWriter::SetState(uint32_t state) {
    if (m_view == nullptr) return;
    auto* hdr = reinterpret_cast<ShmHeader*>(m_view);
    std::atomic_ref<uint32_t>(hdr->state).store(state, std::memory_order_release);
}

bool ShmWriter::AcquireBackSlot(uint32_t width, uint32_t height, uint8_t*& outDst,
                                uint32_t& outStride) {
    outDst    = nullptr;
    outStride = 0;
    if (m_view == nullptr || width != m_width || height != m_height) return false;

    const uint32_t    nextSlot  = 1u - (m_activeSlot & 1u);
    const std::size_t slotBytes = static_cast<std::size_t>(m_stride) * m_height;
    outDst           = m_view + sizeof(ShmHeader) + static_cast<std::size_t>(nextSlot) * slotBytes;
    outStride        = m_stride;
    m_pendingSlot    = nextSlot;
    m_hasPendingSlot = true;
    return true;
}

bool ShmWriter::CommitBackSlot() {
    if (m_view == nullptr || ! m_hasPendingSlot) return false;

    const uint32_t nextSlot = m_pendingSlot;
    m_hasPendingSlot        = false;
    m_activeSlot            = nextSlot;
    ++m_frameSeq;

    auto* hdr = reinterpret_cast<ShmHeader*>(m_view);
    // Publish activeSlot with release semantics (back slot pixels are already complete),
    // then publish frameSeq with release semantics so the reader's seqlock observes the new frame.
    std::atomic_ref<uint32_t>(hdr->activeSlot).store(nextSlot, std::memory_order_release);
    std::atomic_ref<uint64_t>(hdr->frameSeq).store(m_frameSeq, std::memory_order_release);
    return true;
}

bool ShmWriter::PublishFrame(const uint8_t* bgraPixels, uint32_t width, uint32_t height,
                             uint32_t srcStride) {
    if (bgraPixels == nullptr) return false;
    uint8_t* dst       = nullptr;
    uint32_t dstStride = 0;
    if (! AcquireBackSlot(width, height, dst, dstStride)) return false;

    const std::size_t slotBytes = static_cast<std::size_t>(dstStride) * m_height;
    if (srcStride == dstStride) {
        std::memcpy(dst, bgraPixels, slotBytes);
    } else {
        for (uint32_t y = 0; y < m_height; ++y) {
            std::memcpy(dst + static_cast<std::size_t>(y) * dstStride,
                        bgraPixels + static_cast<std::size_t>(y) * srcStride,
                        dstStride);
        }
    }
    return CommitBackSlot();
}

} // namespace lcdfusion_wpe
