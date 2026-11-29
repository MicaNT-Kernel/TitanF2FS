#pragma once

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace titanf2fs {

// ============================================================================
// Abstract Block Device Interface (MemoryBlockDevice & FileBlockDevice)
// ============================================================================
class IBlockDevice {
public:
    virtual ~IBlockDevice() = default;

    [[nodiscard]] virtual uint32_t getBlockSize() const noexcept = 0;
    [[nodiscard]] virtual uint64_t getTotalBlocks() const noexcept = 0;
    [[nodiscard]] virtual uint64_t getTotalBytes() const noexcept {
        return getTotalBlocks() * static_cast<uint64_t>(getBlockSize());
    }
    [[nodiscard]] virtual bool isReadOnly() const noexcept = 0;
    [[nodiscard]] virtual bool isOnline() const noexcept = 0;
    virtual void setOnline(bool online) noexcept = 0;
    [[nodiscard]] virtual const std::string& getDeviceName() const noexcept = 0;

    virtual bool readBlock(uint64_t blkAddr, void* outBuf) = 0;
    virtual bool writeBlock(uint64_t blkAddr, const void* inBuf) = 0;
    virtual bool flush() = 0;

    virtual bool readBytes(uint64_t offset, size_t size, void* outBuf) {
        if (size == 0) return true;
        if (!outBuf || !isOnline()) return false;
        const uint32_t bs = getBlockSize();
        const uint64_t total = getTotalBytes();
        if (bs == 0 || offset > total || size > total - offset) return false;

        auto* dst = static_cast<uint8_t*>(outBuf);
        std::vector<uint8_t> blkBuf(bs, 0);
        size_t done = 0;
        while (done < size) {
            const uint64_t curOff = offset + done;
            const uint64_t blk = curOff / bs;
            const size_t blkOff = static_cast<size_t>(curOff % bs);
            const size_t chunk = std::min<size_t>(size - done, static_cast<size_t>(bs) - blkOff);
            if (blkOff == 0 && chunk == bs) {
                if (!readBlock(blk, dst + done)) return false;
            } else {
                if (!readBlock(blk, blkBuf.data())) return false;
                std::memcpy(dst + done, blkBuf.data() + blkOff, chunk);
            }
            done += chunk;
        }
        return true;
    }

    virtual bool writeBytes(uint64_t offset, size_t size, const void* inBuf) {
        if (size == 0) return true;
        if (!inBuf || !isOnline() || isReadOnly()) return false;
        const uint32_t bs = getBlockSize();
        const uint64_t total = getTotalBytes();
        if (bs == 0 || offset > total || size > total - offset) return false;

        const auto* src = static_cast<const uint8_t*>(inBuf);
        std::vector<uint8_t> blkBuf(bs, 0);
        size_t done = 0;
        while (done < size) {
            const uint64_t curOff = offset + done;
            const uint64_t blk = curOff / bs;
            const size_t blkOff = static_cast<size_t>(curOff % bs);
            const size_t chunk = std::min<size_t>(size - done, static_cast<size_t>(bs) - blkOff);
            if (blkOff == 0 && chunk == bs) {
                if (!writeBlock(blk, src + done)) return false;
            } else {
                if (!readBlock(blk, blkBuf.data())) return false;
                std::memcpy(blkBuf.data() + blkOff, src + done, chunk);
                if (!writeBlock(blk, blkBuf.data())) return false;
            }
            done += chunk;
        }
        return true;
    }

    virtual bool writeZeroBlocks(uint64_t startBlk, uint64_t count) {
        if (count == 0) return true;
        if (!isOnline() || isReadOnly()) return false;
        const uint32_t bs = getBlockSize();
        const uint64_t totalBlks = getTotalBlocks();
        if (bs == 0 || startBlk > totalBlks || count > totalBlks - startBlk) return false;
        std::vector<uint8_t> zeros(bs, 0);
        for (uint64_t i = 0; i < count; ++i) {
            if (!writeBlock(startBlk + i, zeros.data())) return false;
        }
        return true;
    }
};

// ============================================================================
// In-Memory Block Device (for unit testing, ramdisks, and deterministic fault injection)
// ============================================================================
class MemoryBlockDevice : public IBlockDevice {
public:
    MemoryBlockDevice(std::string name, uint64_t totalBlocks, uint32_t blockSize = 4096)
        : name_(std::move(name)), blockSize_(blockSize ? blockSize : 4096U) {
        if (blockSize_ > 0 && totalBlocks <= (std::numeric_limits<size_t>::max)() / blockSize_) {
            totalBlocks_ = totalBlocks;
            storage_.resize(static_cast<size_t>(totalBlocks_ * static_cast<uint64_t>(blockSize_)), 0);
            isOnline_ = (totalBlocks_ > 0);
        }
    }

    [[nodiscard]] uint32_t getBlockSize() const noexcept override { return blockSize_; }
    [[nodiscard]] uint64_t getTotalBlocks() const noexcept override { return totalBlocks_; }
    [[nodiscard]] bool isReadOnly() const noexcept override { return readOnly_; }
    void setReadOnly(bool ro) noexcept {
        std::lock_guard<std::mutex> lock(ioMutex_);
        readOnly_ = ro;
    }
    [[nodiscard]] bool isOnline() const noexcept override { return isOnline_; }
    void setOnline(bool online) noexcept override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        isOnline_ = online;
    }
    [[nodiscard]] const std::string& getDeviceName() const noexcept override { return name_; }

    bool readBlock(uint64_t blkAddr, void* outBuf) override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOnline_ || !outBuf || blockSize_ == 0 || blkAddr >= totalBlocks_) return false;
        const size_t byteOff = static_cast<size_t>(blkAddr * static_cast<uint64_t>(blockSize_));
        std::memcpy(outBuf, storage_.data() + byteOff, blockSize_);
        return true;
    }

    bool writeBlock(uint64_t blkAddr, const void* inBuf) override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOnline_ || readOnly_ || !inBuf || blockSize_ == 0 || blkAddr >= totalBlocks_) return false;
        const size_t byteOff = static_cast<size_t>(blkAddr * static_cast<uint64_t>(blockSize_));
        std::memcpy(storage_.data() + byteOff, inBuf, blockSize_);
        return true;
    }

    bool readBytes(uint64_t offset, size_t size, void* outBuf) override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (size == 0) return true;
        if (!isOnline_ || !outBuf) return false;
        if (offset > storage_.size() || size > storage_.size() - static_cast<size_t>(offset)) return false;
        std::memcpy(outBuf, storage_.data() + static_cast<size_t>(offset), size);
        return true;
    }

    bool writeBytes(uint64_t offset, size_t size, const void* inBuf) override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (size == 0) return true;
        if (!isOnline_ || readOnly_ || !inBuf) return false;
        if (offset > storage_.size() || size > storage_.size() - static_cast<size_t>(offset)) return false;
        std::memcpy(storage_.data() + static_cast<size_t>(offset), inBuf, size);
        return true;
    }

    bool writeZeroBlocks(uint64_t startBlk, uint64_t count) override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (count == 0) return true;
        if (!isOnline_ || readOnly_ || blockSize_ == 0) return false;
        if (startBlk > totalBlocks_ || count > totalBlocks_ - startBlk) return false;
        const size_t byteOff = static_cast<size_t>(startBlk * static_cast<uint64_t>(blockSize_));
        const size_t byteLen = static_cast<size_t>(count * static_cast<uint64_t>(blockSize_));
        std::memset(storage_.data() + byteOff, 0, byteLen);
        return true;
    }

    bool flush() override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return isOnline_;
    }

    std::vector<uint8_t>& getRawStorage() noexcept { return storage_; }
    const std::vector<uint8_t>& getRawStorage() const noexcept { return storage_; }

private:
    mutable std::mutex ioMutex_;
    std::string name_;
    uint32_t blockSize_{4096};
    uint64_t totalBlocks_{0};
    bool readOnly_{false};
    bool isOnline_{false};
    std::vector<uint8_t> storage_;
};

// ============================================================================
// Persistent Win32 / POSIX File & Raw Block Device
// ============================================================================
class FileBlockDevice : public IBlockDevice {
public:
    FileBlockDevice(std::string name,
                    std::string filePath,
                    uint32_t blockSize = 4096,
                    uint64_t defaultSizeBytes = 0,
                    bool readOnly = false,
                    bool createIfMissing = true,
                    bool truncateExisting = false)
        : name_(std::move(name)),
          filePath_(std::move(filePath)),
          blockSize_(blockSize ? blockSize : 4096U),
          readOnly_(readOnly),
          ioMutex_(std::make_unique<std::mutex>()) {
        openFile(defaultSizeBytes, createIfMissing, truncateExisting);
    }

    ~FileBlockDevice() override {
        closeFile();
    }

    FileBlockDevice(const FileBlockDevice&) = delete;
    FileBlockDevice& operator=(const FileBlockDevice&) = delete;

    FileBlockDevice(FileBlockDevice&& other) noexcept
        : ioMutex_(std::make_unique<std::mutex>()) {
        *this = std::move(other);
    }

    FileBlockDevice& operator=(FileBlockDevice&& other) noexcept {
        if (this != &other) {
            closeFile();
            name_ = std::move(other.name_);
            filePath_ = std::move(other.filePath_);
            blockSize_ = other.blockSize_;
            ioSectorSize_ = other.ioSectorSize_;
            totalBlocks_ = other.totalBlocks_;
            totalBytes_ = other.totalBytes_;
            readOnly_ = other.readOnly_;
            isOnline_ = other.isOnline_;
            isRawDevice_ = other.isRawDevice_;
            if (!ioMutex_) ioMutex_ = std::make_unique<std::mutex>();
#ifdef _WIN32
            hFile_ = other.hFile_;
            other.hFile_ = INVALID_HANDLE_VALUE;
#else
            fd_ = other.fd_;
            other.fd_ = -1;
#endif
            other.isOnline_ = false;
        }
        return *this;
    }

    [[nodiscard]] uint32_t getBlockSize() const noexcept override { return blockSize_; }
    [[nodiscard]] uint64_t getTotalBlocks() const noexcept override { return totalBlocks_; }
    [[nodiscard]] uint64_t getTotalBytes() const noexcept override { return totalBytes_; }
    [[nodiscard]] bool isReadOnly() const noexcept override { return readOnly_; }
    [[nodiscard]] bool isOnline() const noexcept override { return isOnline_; }
    void setOnline(bool online) noexcept override {
        std::lock_guard<std::mutex> lock(*ioMutex_);
        isOnline_ = online;
    }
    [[nodiscard]] const std::string& getDeviceName() const noexcept override { return name_; }
    [[nodiscard]] const std::string& getFilePath() const noexcept { return filePath_; }

    bool readBlock(uint64_t blkAddr, void* outBuf) override {
        std::lock_guard<std::mutex> lock(*ioMutex_);
        if (!isOnline_ || !outBuf || blockSize_ == 0 || blkAddr >= totalBlocks_) return false;
        if (blkAddr > (std::numeric_limits<uint64_t>::max)() / blockSize_) return false;
        return readBytesLocked(blkAddr * static_cast<uint64_t>(blockSize_), blockSize_, outBuf);
    }

    bool writeBlock(uint64_t blkAddr, const void* inBuf) override {
        std::lock_guard<std::mutex> lock(*ioMutex_);
        if (!isOnline_ || readOnly_ || !inBuf || blockSize_ == 0 || blkAddr >= totalBlocks_) return false;
        if (blkAddr > (std::numeric_limits<uint64_t>::max)() / blockSize_) return false;
        return writeBytesLocked(blkAddr * static_cast<uint64_t>(blockSize_), blockSize_, inBuf);
    }

    bool readBytes(uint64_t offset, size_t size, void* outBuf) override {
        std::lock_guard<std::mutex> lock(*ioMutex_);
        if (size == 0) return true;
        if (!isOnline_ || !outBuf) return false;
        if (offset > totalBytes_ || size > totalBytes_ - offset) return false;
        return readBytesLocked(offset, size, outBuf);
    }

    bool writeBytes(uint64_t offset, size_t size, const void* inBuf) override {
        std::lock_guard<std::mutex> lock(*ioMutex_);
        if (size == 0) return true;
        if (!isOnline_ || readOnly_ || !inBuf) return false;
        if (offset > totalBytes_ || size > totalBytes_ - offset) return false;
        return writeBytesLocked(offset, size, inBuf);
    }

    bool writeZeroBlocks(uint64_t startBlk, uint64_t count) override {
        std::lock_guard<std::mutex> lock(*ioMutex_);
        if (count == 0) return true;
        if (!isOnline_ || readOnly_ || blockSize_ == 0) return false;
        if (startBlk > totalBlocks_ || count > totalBlocks_ - startBlk) return false;

        constexpr uint64_t CHUNK_BLOCKS = 256ULL; // 1 MiB chunk at 4 KiB blocks
        const size_t chunkBytes = static_cast<size_t>(std::min<uint64_t>(count, CHUNK_BLOCKS)) * blockSize_;
        std::vector<uint8_t> zeros(chunkBytes, 0);

        uint64_t remaining = count;
        uint64_t curBlk = startBlk;
        while (remaining > 0) {
            const uint64_t step = std::min<uint64_t>(remaining, CHUNK_BLOCKS);
            const size_t bytes = static_cast<size_t>(step) * blockSize_;
            if (!writeBytesLocked(curBlk * static_cast<uint64_t>(blockSize_), bytes, zeros.data())) {
                return false;
            }
            curBlk += step;
            remaining -= step;
        }
        return true;
    }

    bool flush() override {
        std::lock_guard<std::mutex> lock(*ioMutex_);
        if (!isOnline_) return false;
        if (readOnly_) return true;
#ifdef _WIN32
        if (hFile_ == INVALID_HANDLE_VALUE || hFile_ == nullptr) return false;
        return FlushFileBuffers(hFile_) != FALSE;
#else
        if (fd_ < 0) return false;
        return ::fdatasync(fd_) == 0;
#endif
    }

    void close() {
        closeFile();
    }

private:
#ifdef _WIN32
    bool readFileOverlappedExactLocked(uint64_t offset, size_t size, void* outBuf) {
        auto* dst = static_cast<uint8_t*>(outBuf);
        size_t totalRead = 0;
        while (totalRead < size) {
            const uint64_t curOff = offset + totalRead;
            const DWORD toRead = static_cast<DWORD>(std::min<size_t>(size - totalRead, 16ULL * 1024 * 1024));
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(curOff & 0xFFFFFFFFULL);
            ov.OffsetHigh = static_cast<DWORD>(curOff >> 32);
            DWORD bytesRead = 0;
            if (!ReadFile(hFile_, dst + totalRead, toRead, &bytesRead, &ov) || bytesRead == 0) {
                return false;
            }
            totalRead += bytesRead;
        }
        return true;
    }

    bool writeFileOverlappedExactLocked(uint64_t offset, size_t size, const void* inBuf) {
        const auto* src = static_cast<const uint8_t*>(inBuf);
        size_t totalWritten = 0;
        while (totalWritten < size) {
            const uint64_t curOff = offset + totalWritten;
            const DWORD toWrite = static_cast<DWORD>(std::min<size_t>(size - totalWritten, 16ULL * 1024 * 1024));
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(curOff & 0xFFFFFFFFULL);
            ov.OffsetHigh = static_cast<DWORD>(curOff >> 32);
            DWORD written = 0;
            if (!WriteFile(hFile_, src + totalWritten, toWrite, &written, &ov) || written == 0) {
                return false;
            }
            totalWritten += written;
        }
        return true;
    }

    bool readBytesSectorAlignedLocked(uint64_t offset, size_t size, void* outBuf) {
        const uint64_t sec = ioSectorSize_ ? ioSectorSize_ : 512U;
        if (offset > (std::numeric_limits<uint64_t>::max)() - size) return false;
        auto* dst = static_cast<uint8_t*>(outBuf);
        size_t done = 0;
        constexpr size_t MAX_BOUNCE = 1024 * 1024;
        std::vector<uint8_t> bounce;

        while (done < size) {
            const uint64_t curOff = offset + done;
            const uint64_t alignedStart = (curOff / sec) * sec;
            const size_t headPad = static_cast<size_t>(curOff - alignedStart);
            const size_t maxPayload = (MAX_BOUNCE > headPad) ? (MAX_BOUNCE - headPad) : static_cast<size_t>(sec);
            const size_t step = std::min<size_t>(size - done, maxPayload);
            const uint64_t alignedLen = ((headPad + step + sec - 1) / sec) * sec;

            if (bounce.size() < alignedLen) {
                bounce.resize(static_cast<size_t>(alignedLen));
            }
            if (!readFileOverlappedExactLocked(alignedStart, static_cast<size_t>(alignedLen), bounce.data())) {
                return false;
            }
            std::memcpy(dst + done, bounce.data() + headPad, step);
            done += step;
        }
        return true;
    }

    bool writeBytesSectorAlignedLocked(uint64_t offset, size_t size, const void* inBuf) {
        const uint64_t sec = ioSectorSize_ ? ioSectorSize_ : 512U;
        if (offset > (std::numeric_limits<uint64_t>::max)() - size) return false;
        const auto* src = static_cast<const uint8_t*>(inBuf);
        size_t done = 0;
        constexpr size_t MAX_BOUNCE = 1024 * 1024;
        std::vector<uint8_t> bounce;

        while (done < size) {
            const uint64_t curOff = offset + done;
            const uint64_t alignedStart = (curOff / sec) * sec;
            const size_t headPad = static_cast<size_t>(curOff - alignedStart);
            const size_t maxPayload = (MAX_BOUNCE > headPad) ? (MAX_BOUNCE - headPad) : static_cast<size_t>(sec);
            const size_t step = std::min<size_t>(size - done, maxPayload);
            const uint64_t alignedLen = ((headPad + step + sec - 1) / sec) * sec;

            if (bounce.size() < alignedLen) {
                bounce.resize(static_cast<size_t>(alignedLen));
            }
            if (headPad != 0 || step != alignedLen) {
                if (!readFileOverlappedExactLocked(alignedStart, static_cast<size_t>(alignedLen), bounce.data())) {
                    return false;
                }
            }
            std::memcpy(bounce.data() + headPad, src + done, step);
            if (!writeFileOverlappedExactLocked(alignedStart, static_cast<size_t>(alignedLen), bounce.data())) {
                return false;
            }
            done += step;
        }
        return true;
    }
#endif

    bool readBytesLocked(uint64_t offset, size_t size, void* outBuf) {
#ifdef _WIN32
        if (hFile_ == INVALID_HANDLE_VALUE || hFile_ == nullptr) return false;
        const uint64_t sec = ioSectorSize_ ? ioSectorSize_ : 512U;
        const bool unaligned = ((offset % sec) != 0) || ((size % sec) != 0);
        if (isRawDevice_ && unaligned) {
            return readBytesSectorAlignedLocked(offset, size, outBuf);
        }
        if (readFileOverlappedExactLocked(offset, size, outBuf)) {
            return true;
        }
        if (unaligned && GetLastError() == ERROR_INVALID_PARAMETER) {
            isRawDevice_ = true;
            return readBytesSectorAlignedLocked(offset, size, outBuf);
        }
        return false;
#else
        if (fd_ < 0) return false;
        auto* dst = static_cast<uint8_t*>(outBuf);
        size_t totalRead = 0;
        while (totalRead < size) {
            const ssize_t n = ::pread(fd_, dst + totalRead, size - totalRead,
                                      static_cast<off_t>(offset + totalRead));
            if (n < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (n == 0) return false;
            totalRead += static_cast<size_t>(n);
        }
        return true;
#endif
    }

    bool writeBytesLocked(uint64_t offset, size_t size, const void* inBuf) {
#ifdef _WIN32
        if (hFile_ == INVALID_HANDLE_VALUE || hFile_ == nullptr) return false;
        const uint64_t sec = ioSectorSize_ ? ioSectorSize_ : 512U;
        const bool unaligned = ((offset % sec) != 0) || ((size % sec) != 0);
        if (isRawDevice_ && unaligned) {
            return writeBytesSectorAlignedLocked(offset, size, inBuf);
        }
        if (writeFileOverlappedExactLocked(offset, size, inBuf)) {
            return true;
        }
        if (unaligned && GetLastError() == ERROR_INVALID_PARAMETER) {
            isRawDevice_ = true;
            return writeBytesSectorAlignedLocked(offset, size, inBuf);
        }
        return false;
#else
        if (fd_ < 0) return false;
        const auto* src = static_cast<const uint8_t*>(inBuf);
        size_t totalWritten = 0;
        while (totalWritten < size) {
            const ssize_t n = ::pwrite(fd_, src + totalWritten, size - totalWritten,
                                       static_cast<off_t>(offset + totalWritten));
            if (n < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (n == 0) return false;
            totalWritten += static_cast<size_t>(n);
        }
        return true;
#endif
    }

    void openFile(uint64_t defaultSizeBytes, bool createIfMissing, bool truncateExisting) {
        std::lock_guard<std::mutex> lock(*ioMutex_);
        ioSectorSize_ = 512U;
        isRawDevice_ = false;
        totalBlocks_ = 0;
        totalBytes_ = 0;
        isOnline_ = false;

#ifdef _WIN32
        isRawDevice_ = (filePath_.rfind("\\\\.\\", 0) == 0 || filePath_.rfind("\\\\?\\", 0) == 0 ||
                        filePath_.rfind("\\??\\", 0) == 0);
        DWORD access = GENERIC_READ;
        if (!readOnly_) access |= GENERIC_WRITE;
        const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;

        DWORD creation = OPEN_EXISTING;
        if (!readOnly_ && !isRawDevice_) {
            if (truncateExisting) {
                creation = CREATE_ALWAYS;
            } else if (createIfMissing) {
                creation = OPEN_ALWAYS;
            }
        }

        hFile_ = CreateFileA(
            filePath_.c_str(),
            access,
            share,
            nullptr,
            creation,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS,
            nullptr
        );
        if (hFile_ == INVALID_HANDLE_VALUE) {
            return;
        }

        LARGE_INTEGER liSize{};
        bool gotSize = (GetFileSizeEx(hFile_, &liSize) != FALSE);
        if (gotSize && liSize.QuadPart > 0 && !truncateExisting) {
            totalBytes_ = static_cast<uint64_t>(liSize.QuadPart);
        } else {
            GET_LENGTH_INFORMATION lenInfo{};
            DWORD bytesReturned = 0;
            if (isRawDevice_ &&
                DeviceIoControl(hFile_, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0,
                                &lenInfo, sizeof(lenInfo), &bytesReturned, nullptr) &&
                lenInfo.Length.QuadPart > 0) {
                totalBytes_ = static_cast<uint64_t>(lenInfo.Length.QuadPart);
            } else if (!readOnly_ && !isRawDevice_ && defaultSizeBytes > 0 &&
                       defaultSizeBytes <= static_cast<uint64_t>((std::numeric_limits<LONGLONG>::max)())) {
                LARGE_INTEGER targetSize{};
                targetSize.QuadPart = static_cast<LONGLONG>(defaultSizeBytes);
                if (SetFilePointerEx(hFile_, targetSize, nullptr, FILE_BEGIN) && SetEndOfFile(hFile_)) {
                    totalBytes_ = defaultSizeBytes;
                }
            } else if (gotSize && liSize.QuadPart >= 0) {
                totalBytes_ = static_cast<uint64_t>(liSize.QuadPart);
            }
        }

        if (!gotSize || isRawDevice_) {
            isRawDevice_ = true;
            DISK_GEOMETRY geom{};
            DWORD bytesReturned = 0;
            if (DeviceIoControl(hFile_, IOCTL_DISK_GET_DRIVE_GEOMETRY, nullptr, 0,
                                &geom, sizeof(geom), &bytesReturned, nullptr)) {
                const uint32_t bps = geom.BytesPerSector;
                if (bps >= 512 && bps <= 65536 && (bps & (bps - 1)) == 0) {
                    ioSectorSize_ = bps;
                }
            }
        }
#else
        int flags = readOnly_ ? O_RDONLY : O_RDWR;
        if (!readOnly_) {
            if (createIfMissing) flags |= O_CREAT;
            if (truncateExisting) flags |= O_TRUNC;
        }
        fd_ = ::open(filePath_.c_str(), flags, 0644);
        if (fd_ < 0) {
            return;
        }

        struct stat st{};
        if (::fstat(fd_, &st) == 0 && st.st_size > 0 && !truncateExisting) {
            totalBytes_ = static_cast<uint64_t>(st.st_size);
        } else if (!readOnly_ && defaultSizeBytes > 0) {
            if (::ftruncate(fd_, static_cast<off_t>(defaultSizeBytes)) == 0) {
                totalBytes_ = defaultSizeBytes;
            }
        } else if (::fstat(fd_, &st) == 0 && st.st_size >= 0) {
            totalBytes_ = static_cast<uint64_t>(st.st_size);
        }
#endif

        totalBlocks_ = totalBytes_ / blockSize_;
        isOnline_ = (totalBlocks_ > 0);
    }

    void closeFile() {
        if (!ioMutex_) return;
        std::lock_guard<std::mutex> lock(*ioMutex_);
#ifdef _WIN32
        if (hFile_ != INVALID_HANDLE_VALUE && hFile_ != nullptr) {
            CloseHandle(hFile_);
            hFile_ = INVALID_HANDLE_VALUE;
        }
#else
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
#endif
        isOnline_ = false;
    }

    std::string name_;
    std::string filePath_;
    uint32_t blockSize_{4096};
    uint32_t ioSectorSize_{512};
    uint64_t totalBlocks_{0};
    uint64_t totalBytes_{0};
    bool readOnly_{false};
    bool isOnline_{false};
    bool isRawDevice_{false};
    std::unique_ptr<std::mutex> ioMutex_;
#ifdef _WIN32
    HANDLE hFile_{INVALID_HANDLE_VALUE};
#else
    int fd_{-1};
#endif
};

} // namespace titanf2fs
