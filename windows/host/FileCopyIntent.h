#pragma once
#include <cstdint>
#include <atomic>
#include <mutex>
#include <string_view>
#include <string>
#include <optional>
#include <utility>

namespace tv {
// 只识别本次桌面会话发来的 Ctrl+C，不监听本机按键。
class FileCopyIntent {
    std::mutex mutex_;
    uint64_t until_ = 0;
    uint32_t previous_ = 0;
    uint64_t generation_ = 0;
    uint64_t retryUntil_ = 0;
    std::optional<std::string> prepared_;
    uint64_t expires_ = 0;
    void expire(uint64_t now) {
        if (prepared_ && now >= expires_) {
            prepared_.reset();
            stage.store("expired");
        }
        if (until_ && (now >= until_ || (retryUntil_ && now >= retryUntil_))) {
            stage.store(retryUntil_ ? "clipboard-busy" : "unchanged");
            prepared_ = retryUntil_ ?
                R"({"error":"被控机暂时无法读取文件列表，请重新复制"})" :
                R"({"error":"被控机剪贴板没有更新，请选中文件后再按 Ctrl+C"})";
            expires_ = now + 10000;
            until_ = 0;
        }
    }
public:
    std::atomic<uint64_t> heartbeat{0};
    // 仅向被控机本机状态页提供阶段，不记录文件名、按键内容或配对标识。
    std::atomic<const char*> stage{"idle"};
    static bool copyKey(const uint8_t* data, size_t len) {
        return len == 8 && data[0] == 5 && (data[1] & 15) == 2 && !data[2] && data[3] == 4 &&
               std::string_view(reinterpret_cast<const char*>(data+4),4) == "KeyC";
    }
    void begin(uint32_t sequence, uint64_t now) {
        std::lock_guard lock(mutex_);
        stage.store("waiting");
        prepared_.reset();
        ++generation_;
        retryUntil_ = 0;
        previous_ = sequence;
        until_ = now + 5000;
    }
    uint64_t eligible(uint32_t sequence, uint64_t now) {
        std::lock_guard lock(mutex_);
        expire(now);
        if (!until_ || sequence == previous_) return 0;
        stage.store("reading");
        return generation_;
    }
    // 仅在 Windows 尚未提供有效格式时短暂等待，文字、图片等明确内容立即结束。
    bool finish(uint64_t generation, bool waiting, uint64_t now, std::string manifest = {}) {
        std::lock_guard lock(mutex_);
        if (!generation || generation != generation_ || !until_) return false;
        if (waiting) {
            if (!retryUntil_) retryUntil_ = now + 1500;
            return false;
        }
        until_ = 0;
        if (manifest.empty() || manifest == R"({"entries":[]})") {
            stage.store("non-file");
        } else {
            prepared_ = std::move(manifest);
            expires_ = now + 10000;
            stage.store("prepared");
        }
        return true;
    }
    bool pending(uint64_t now) {
        std::lock_guard lock(mutex_);
        expire(now);
        return until_ != 0;
    }
    std::optional<std::string> take(uint64_t now) {
        std::lock_guard lock(mutex_);
        expire(now);
        if (!prepared_) return std::nullopt;
        if (stage.load()==std::string_view("prepared")) stage.store("sent");
        return std::exchange(prepared_,std::nullopt);
    }
};
}
