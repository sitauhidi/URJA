#ifndef THREAD_INFO_HPP
#define THREAD_INFO_HPP

#include <pthread.h>
#include <papi.h>
#include <unistd.h>
#include <string>
#include <vector>
#include "LoggerManager.hpp"

class ThreadInfo {
public:
    ThreadInfo(pid_t tid, pthread_t pthreadId);
    ~ThreadInfo();
    bool isFinished() const;
    void markFinished();
    void updateCounters();
    void printDelta(const char* timestamp, LogTag tag);
    void printCumulative(const char* timestamp, LogTag tag);
    pthread_t getPthreadId() const;
    pid_t getTid() const;

private:
    static void reportAddFailure(const std::string& name, int rc);

    pid_t tid_;
    pthread_t pthreadId_;
    bool finished_;
    int eventSet_;
    // Names of the events actually added to eventSet_, in eventset order.
    // A subset of PapiEventRegistry's list: an event whose name resolves
    // but can't be counted on this CPU (e.g. PAPI_RES_STL on Sapphire
    // Rapids) fails PAPI_add_event and is left out, so values read from
    // eventSet_ must be labelled from this list, not the registry's.
    std::vector<std::string> names_;
    std::vector<long long> prevValues_;
};

#endif
