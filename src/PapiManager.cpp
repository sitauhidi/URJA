#include "PapiManager.hpp"
#include "LoggerManager.hpp"
#include <algorithm>
#include <cstdio>
#include <chrono>
#include <unordered_map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <iostream>

static pthread_t monitorThreadId_;
static pthread_t mainThreadId_;

// PAPI_thread_init wants a function pointer of exactly this signature.
// Passing pthread_self itself via a raw (unsigned long (*)(void)) cast is
// the idiom most PAPI examples use, but it's still a function-pointer type
// pun -- technically UB even where pthread_t and unsigned long share a
// representation, and this project builds with -flto, which gives the
// compiler more license to miscompile UB than a non-LTO build would. A
// real wrapper with the exact expected signature avoids the pun entirely.
static unsigned long papiThreadId() {
    return static_cast<unsigned long>(pthread_self());
}

PapiManager::PapiManager() {}

PapiManager& PapiManager::getInstance() {
    static PapiManager instance;
    return instance;
}

void PapiManager::setMonitorThread(pthread_t id) {
    monitorThreadId_ = id;
}

void PapiManager::initialize() {
    mainThreadId_ = pthread_self();
    if (PAPI_library_init(PAPI_VER_CURRENT) != PAPI_VER_CURRENT)
        LoggerManager::getInstance().logLine("INIT", LogTag::ERROR, "PAPI initialization failed.");
    // NOTE: PAPI_thread_init(papiThreadId) belongs here per PAPI's own
    // documented multithreading contract, but empirically, on this specific
    // PAPI installation, calling it here causes a deterministic segfault
    // immediately at startup (single-threaded, before any real work,
    // reproduced identically across two different call forms: a raw
    // function-pointer cast of pthread_self, and a proper same-signature
    // wrapper). Removed pending further investigation into why this PAPI
    // build/version doesn't tolerate it -- see conversation history. The
    // other two fixes (PapiEventRegistry's std::call_once,
    // MonitorManager::stop()'s pthread_join) stand on their own and still
    // address real races independent of this.
}

void PapiManager::registerThread(pid_t tid, pthread_t ptid) {
    std::unique_lock lock(threadsMutex_);
    if (threads_.find(tid) == threads_.end()) {
        threads_[tid] = std::make_unique<ThreadInfo>(tid, ptid);
    }
}

void PapiManager::markThreadFinished(pid_t tid) {
    std::unique_lock lock(threadsMutex_);
    auto it = threads_.find(tid);
    if (it != threads_.end()) {
        it->second->markFinished();
    } else {
        LoggerManager::getInstance().logLine("THREAD", LogTag::ERROR, "Tried to mark unknown TID as finished.");
        std::cout << "Error TID: " << tid << std::endl;
        return;
    }
}

void PapiManager::updateAllThreads(const char* timestamp) {
    std::shared_lock lock(threadsMutex_);
    for (const auto& [tid, thread] : threads_) {
        if (!thread->isFinished()) {
            LogTag tag =
                pthread_equal(thread->getPthreadId(), monitorThreadId_) ? LogTag::MONITOR :
                pthread_equal(thread->getPthreadId(), mainThreadId_)     ? LogTag::MAIN :
                                                                            LogTag::THREAD;
            thread->printDelta(timestamp, tag);
        }
    }
}

void PapiManager::finalize() {
    std::shared_lock lock(threadsMutex_);

    std::chrono::time_point<std::chrono::steady_clock> now = std::chrono::steady_clock::now();
    std::chrono::milliseconds millis = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch());
    std::string ts = std::to_string(millis.count());

    auto printIfPresent = [&](pthread_t ptid, LogTag tag) {
        for (const auto& [tid, thread] : threads_) {
            if (pthread_equal(thread->getPthreadId(), ptid)) {
                thread->printDelta(ts.c_str(), tag);
                break;
            }
        }
    };

    printIfPresent(mainThreadId_, LogTag::MAIN);
    printIfPresent(monitorThreadId_, LogTag::MONITOR);
}
