#pragma once
#include "HostInternal.h"
#include <charconv>
#include <condition_variable>
#include <map>
#include <thread>

namespace tv::host_detail {
// 每个服务实例独立保存上传进度。只有完整提交后才解除文件的待删除状态。
class UploadParts {
    using Clock = std::chrono::steady_clock;
    struct Destination {
        std::string directory, kind, relativePath, transferId, folder;
        bool operator==(const Destination&) const = default;
    };
    struct Entry {
        Transfer::UploadFile file;
        std::string name;
        Destination destination;
        bool busy = false;
        std::atomic_bool cancelled{false};
        uint64_t total = 0;
        uint64_t offset = 0;
        Clock::time_point touched = Clock::now();
        ~Entry() {
            if (file.handle != INVALID_HANDLE_VALUE) CloseHandle(file.handle);
        }
    };
    std::mutex mutex_;
    std::map<std::pair<std::string, std::string>, Entry> entries_;
    std::condition_variable_any wake_;
    std::jthread cleanup_{[this](std::stop_token stop) {
        std::unique_lock lock(mutex_);
        while (!stop.stop_requested()) {
            wake_.wait_for(lock, stop, std::chrono::minutes(1), [] { return false; });
            const auto cutoff = Clock::now() - std::chrono::minutes(30);
            std::erase_if(entries_, [&](const auto& item) { return !item.second.busy && item.second.touched < cutoff; });
        }
    }};

    static bool parse(const std::string& text, uint64_t& value) {
        const auto end = text.data() + text.size();
        const auto result = std::from_chars(text.data(), end, value);
        return result.ec == std::errc{} && result.ptr == end;
    }

public:
    void accept(Transfer& transfer, const std::string& owner, const Req& r, Res& res,
                const http::ContentReader& read) {
        const auto id = r.get_header_value("X-Upload-Id");
        if (id.size() != 32 || id.find_first_not_of("0123456789abcdef") != std::string::npos)
            return replyError(res, "Invalid upload ID", 400);
        const auto key = std::make_pair(owner, id);
        if (r.get_header_value("X-Cancel") == "1") {
            std::lock_guard lock(mutex_);
            auto it = entries_.find(key);
            if (it != entries_.end()) {
                if (it->second.busy) it->second.cancelled = true;
                else entries_.erase(it);
            }
            return replyEmpty(res);
        }
        Destination target{r.get_header_value("X-Directory"), r.get_header_value("X-Destination"),
                           r.get_header_value("X-Relative-Path"), r.get_header_value("X-Transfer-Id"),
                           r.get_header_value("X-Destination-Path")};
        if (target.kind.empty()) target.kind = "downloads";
        if (target.kind != "downloads" && target.kind != "desktop" &&
            target.kind != "folder" && target.kind != "clipboard")
            return replyError(res, "Invalid upload destination", 400);
        if (!target.directory.empty() && (target.kind != "downloads" || !target.relativePath.empty() ||
            !target.transferId.empty() || !target.folder.empty()))
            return replyError(res, "Conflicting destination", 400);
        const auto name = r.get_header_value("X-Filename");
        uint64_t offset = 0, total = 0;
        const bool query = r.get_header_value("X-Query") == "1";
        if (name.empty() || !parse(r.get_header_value("X-Offset"), offset) ||
            !parse(r.get_header_value("X-Total"), total) || total > 9007199254740991ULL ||
            offset > total || (!query && total && !r.contentLength) || r.contentLength > total - offset ||
            (query && r.contentLength))
            return replyError(res, "Invalid upload range", 400);

        if (res.stopFlag && res.stopFlag->load()) return replyError(res, "Stopping", 503);
        std::unique_lock lock(mutex_);
        auto it = entries_.find(key);
        if (it == entries_.end()) {
            if (offset || query) return replyError(res, "Upload expired", 410);
            if (entries_.size() >= 256) {
                auto oldest = entries_.end();
                for (auto candidate = entries_.begin(); candidate != entries_.end(); ++candidate) {
                    const auto& previous = candidate->second;
                    if (!previous.busy && previous.offset == previous.total &&
                        (oldest == entries_.end() || previous.touched < oldest->second.touched))
                        oldest = candidate;
                }
                if (oldest == entries_.end()) return replyError(res, "Upload queue full", 429);
                entries_.erase(oldest);
            }
            it = entries_.try_emplace(key).first;
            auto& entry = it->second;
            entry.name = name;
            entry.destination = target;
            entry.total = total;
            std::string error;
            int status = 500;
            const bool created = target.directory.empty()
                ? transfer.createUploadFile(name, target.kind, entry.file, &error, target.relativePath,
                                            target.transferId, &status, target.folder)
                : transfer.createSelectedFile(target.directory, name, entry.file, error, status);
            if (!created) {
                entries_.erase(it);
                return replyError(res, error, status);
            }
            // 后续写入只用同一文件句柄，无需跨请求保留拖放目录授权。
            if (!entry.file.folderLeaseKey.empty()) transfer.releaseProbedFolderLease(entry.file.folderLeaseKey);
            FILE_DISPOSITION_INFO discard{TRUE};
            if (!SetFileInformationByHandle(entry.file.handle, FileDispositionInfo, &discard, sizeof(discard))) {
                entries_.erase(it);
                return replyError(res, "Cannot stage upload", 500);
            }
        }
        auto& entry = it->second;
        if (entry.busy) return replyError(res, "Upload busy", 423);
        if (entry.name != name || entry.destination != target || entry.total != total || offset > entry.offset ||
            (!query && offset < entry.offset && offset + r.contentLength > entry.offset))
            return replyError(res, "Conflicting upload range", 409);

        // 在读取网络流之前释放全局锁，不阻塞同一主机上的其他任务。
        if (!query) {
            const bool replay = offset < entry.offset || entry.file.handle == INVALID_HANDLE_VALUE;
            entry.busy = true;
            lock.unlock();
            uint64_t saved = 0;
            bool diskError = false;
            const bool received = read([&](const char* data, size_t size) {
                if (entry.cancelled || (res.stopFlag && res.stopFlag->load())) return false;
                if (replay) return true;
                http::globalTransferPacer().pace(size, res.stopFlag);
                DWORD written = 0;
                if (!WriteFile(entry.file.handle, data, static_cast<DWORD>(size), &written, nullptr) || written != size) {
                    diskError = true;
                    return false;
                }
                saved += written;
                return true;
            });
            lock.lock();
            entry.busy = false;
            entry.touched = Clock::now();
            if (entry.cancelled || diskError) {
                entries_.erase(it);
                return replyError(res, "File upload failed", 500);
            }
            entry.offset += saved;
            if (!received) return replyError(res, "Upload interrupted", 400);
            if (!replay && entry.offset == total) {
                FILE_DISPOSITION_INFO keep{FALSE};
                if (!FlushFileBuffers(entry.file.handle) ||
                    !SetFileInformationByHandle(entry.file.handle, FileDispositionInfo, &keep, sizeof(keep))) {
                    entries_.erase(it);
                    return replyError(res, "Could not save file", 500);
                }
                CloseHandle(entry.file.handle);
                entry.file.handle = INVALID_HANDLE_VALUE;
            }
        }
        entry.touched = Clock::now();
        auto doc = MutJsonDoc::object();
        const auto& path = entry.file.relativePath;
        doc.root().set("offset", entry.offset).set("path", path).set("name", path.substr(path.rfind('/') + 1));
        reply(res, doc);
    }
};
} // namespace tv::host_detail
