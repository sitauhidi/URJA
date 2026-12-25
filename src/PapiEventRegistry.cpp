#include "PapiEventRegistry.hpp"
#include "LoggerManager.hpp"
#include <papi.h>
#include <sstream>
#include <cstdlib>

PapiEventRegistry::PapiEventRegistry() = default;

PapiEventRegistry& PapiEventRegistry::getInstance() {
    static PapiEventRegistry instance;
    return instance;
}

void PapiEventRegistry::initialize() {
    // Every new thread's ThreadInfo constructor calls this unconditionally
    // (see ThreadInfo.cpp), so concurrent first-time callers are the norm,
    // not an edge case -- std::call_once guarantees initializeOnce() below
    // runs exactly once, with every concurrent caller blocking until it's
    // done, rather than racing on the plain-bool guard this used to have
    // (which let multiple threads concurrently push_back into events_/
    // eventNames_, corrupting the vectors).
    std::call_once(initFlag_, [this]() { initializeOnce(); });
}

void PapiEventRegistry::initializeOnce() {
    const char* env = std::getenv("URJA_PAPI_EVENTS");
    std::string eventsStr = env ? std::string(env) : "PAPI_TOT_CYC,PAPI_TOT_INS,PAPI_L3_TCM";

    if (!env) {
        LoggerManager::getInstance().logLine("INIT", LogTag::INFO,
            "URJA_PAPI_EVENTS not set. Using default events: " + eventsStr);
    }

    // PAPI_library_init() (and now PAPI_thread_init()) already ran in
    // PapiManager::initialize(), which always runs before this -- init_urja()
    // calls it, then registerThread() for the main thread, whose ThreadInfo
    // constructor is what reaches here. Calling PAPI_library_init() again
    // was harmless before PAPI_thread_init() existed in this codebase, but
    // re-initializing the library after thread support has already been
    // engaged is what was actually causing the segfault immediately at
    // startup (single-threaded, deterministic, before any real work) --
    // not a race at all. No re-init needed here.

    // Parse comma-separated event names
    std::istringstream iss(eventsStr);
    std::string token;
    while (std::getline(iss, token, ',')) {
        int code;
        if (PAPI_event_name_to_code(token.c_str(), &code) == PAPI_OK) {
            events_.push_back(code);
            eventNames_.emplace_back(token);
        } else {
            LoggerManager::getInstance().logLine("INIT", LogTag::ERROR, "Invalid PAPI event name: " + token);
        }
    }

    if (events_.empty()) {
        LoggerManager::getInstance().logLine("INIT", LogTag::ERROR, "No valid PAPI events found.");
        std::exit(1);
    }

    LoggerManager::getInstance().logLine("INIT", LogTag::DEBUG, "PAPI events loaded.");
}

const std::vector<int>& PapiEventRegistry::getEvents() const {
    return events_;
}

const std::vector<std::string>& PapiEventRegistry::getEventNames() const {
    return eventNames_;
}
