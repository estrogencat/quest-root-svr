#pragma once
// unpacks camera strips (see squeeze.h) on a few threads while the rest are still coming in

#include "squeeze.h"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

class Unpacker {
public:
    struct Strip {
        std::vector<uint8_t> packed;
        uint8_t* out;
        int w, h;
    };

    Unpacker() {
        for (auto& t : threads_) t = std::thread([this] { Work(); });
    }
    ~Unpacker() {
        {
            std::lock_guard<std::mutex> lk(m_);
            closing_ = true;
        }
        added_.notify_all();
        for (auto& t : threads_) t.join();
    }

    // the strip has to stay put until Wait returns
    void Add(Strip* s) {
        {
            std::lock_guard<std::mutex> lk(m_);
            todo_.push_back(s);
            left_++;
        }
        added_.notify_one();
    }

    // helps with what's left. false if any strip was damaged
    bool Wait() {
        std::unique_lock<std::mutex> lk(m_);
        while (!todo_.empty()) Next(lk);
        finished_.wait(lk, [&] { return left_ == 0; });
        bool ok = !damaged_;
        damaged_ = false;
        return ok;
    }

private:
    std::mutex m_;
    std::condition_variable added_, finished_;
    std::deque<Strip*> todo_;
    int left_ = 0;
    bool damaged_ = false, closing_ = false;
    std::thread threads_[3];

    void Next(std::unique_lock<std::mutex>& lk) {
        Strip* s = todo_.front();
        todo_.pop_front();
        lk.unlock();
        bool ok = sq_unpack(s->packed.data(), s->packed.size(), s->out, s->w, s->h);
        lk.lock();
        damaged_ |= !ok;
        if (--left_ == 0) finished_.notify_all();
    }

    void Work() {
        std::unique_lock<std::mutex> lk(m_);
        for (;;) {
            added_.wait(lk, [&] { return closing_ || !todo_.empty(); });
            if (closing_) return;
            Next(lk);
        }
    }
};
