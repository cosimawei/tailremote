#pragma once
#include <atomic>

namespace tv {
// 仅成功建立桌面连接后才布防，文件传输和协商失败不参与。
class DisconnectLock {
    std::atomic_bool armed_{false};
public:
    void connected() { armed_.store(true); }
    bool consume(bool sessionsEmpty) {
        return sessionsEmpty && armed_.exchange(false);
    }
};
}
