#include "ThreadInfo.hpp"
#include "LoggerManager.hpp"
#include "PapiEventRegistry.hpp"
#include <cstdlib> 
#include <sstream>
#include <string>
#include <vector>
#include <iostream>
#include <mutex>
#include <set>

ThreadInfo::ThreadInfo(pid_t tid, pthread_t pthreadId)
    : tid_(tid), pthreadId_(pthreadId), finished_(false) {

    PapiEventRegistry::getInstance().initialize();
    const auto& events = PapiEventRegistry::getInstance().getEvents();
    const auto& names = PapiEventRegistry::getInstance().getEventNames();

    eventSet_ = PAPI_NULL;
    PAPI_create_eventset(&eventSet_);
    PAPI_assign_eventset_component(eventSet_, 0);
    PAPI_attach(eventSet_, tid_);
    for (size_t i = 0; i < events.size(); ++i) {
        int rc = PAPI_add_event(eventSet_, events[i]);
        if (rc == PAPI_OK) {
            names_.push_back(names[i]);
        } else {
            reportAddFailure(names[i], rc);
        }
    }
    PAPI_start(eventSet_);
    prevValues_.assign(names_.size(), 0);
    PAPI_read(eventSet_, prevValues_.data());
}

// Every thread builds its own eventset, so the same failure would otherwise
// be logged once per thread; report each failing event name only once.
void ThreadInfo::reportAddFailure(const std::string& name, int rc) {
    static std::mutex mtx;
    static std::set<std::string> reported;
    {
        std::lock_guard<std::mutex> lock(mtx);
        if (!reported.insert(name).second) return;
    }
    LoggerManager::getInstance().logLine("INIT", LogTag::ERROR,
        "Could not add PAPI event " + name + " (" + PAPI_strerror(rc) +
        "); it will not be counted or reported.");
}

ThreadInfo::~ThreadInfo() {
    PAPI_stop(eventSet_, nullptr);
    PAPI_cleanup_eventset(eventSet_);
    PAPI_destroy_eventset(&eventSet_);
}

bool ThreadInfo::isFinished() const {
    return finished_;
}

void ThreadInfo::markFinished() {
    finished_ = true;
}

void ThreadInfo::updateCounters() {
    std::vector<long long> curr(names_.size());
    if (PAPI_read(eventSet_, curr.data()) == PAPI_OK) {
        for (size_t i = 0; i < names_.size(); ++i)
            prevValues_[i] = curr[i];
    }
}

void ThreadInfo::printDelta(const char* timestamp, LogTag tag) {
    if (PAPI_accum(eventSet_, prevValues_.data()) == PAPI_OK) {
        std::vector<std::pair<std::string, long long>> counters;
        for (size_t i = 0; i < names_.size(); ++i) {
            counters.emplace_back(names_[i], prevValues_[i]);
            // Note: prevValues_ now contains delta; reset to 0 for next cycle
            prevValues_[i] = 0;
        }
        LoggerManager::getInstance().logParams(timestamp, tag, tid_, pthreadId_, counters);
    }
}

pthread_t ThreadInfo::getPthreadId() const {
    return pthreadId_;
}

pid_t ThreadInfo::getTid() const {
    return tid_;
}