#pragma once
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>
#include <stdexcept>
#include <string>

// 阻止两个交易进程同时管理同一数据库。锁覆盖启动核对、主循环与存储线程退出全程。
// 这是操作系统锁：进程崩溃后自动释放。锁文件不删除，避免删除再创建造成两个锁对象。
class ProcessLock {
   public:
    explicit ProcessLock(const std::string& database_path) {
        descriptor_ = open((database_path + ".lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (descriptor_ < 0) throw std::runtime_error("cannot open process lock");
        if (flock(descriptor_, LOCK_EX | LOCK_NB) < 0) {
            close(descriptor_);
            descriptor_ = -1;
            throw std::runtime_error("another process owns this database");
        }
    }
    ~ProcessLock() {
        if (descriptor_ >= 0) close(descriptor_);
    }
    ProcessLock(const ProcessLock&) = delete;
    ProcessLock& operator=(const ProcessLock&) = delete;

   private:
    int descriptor_{-1};
};
