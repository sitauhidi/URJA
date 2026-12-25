#ifndef PAPI_EVENT_REGISTRY_HPP
#define PAPI_EVENT_REGISTRY_HPP

#include <vector>
#include <string>
#include <mutex>

class PapiEventRegistry {
public:
    static PapiEventRegistry& getInstance();
    void initialize();
    const std::vector<int>& getEvents() const;
    const std::vector<std::string>& getEventNames() const;

private:
    PapiEventRegistry();
    void initializeOnce();
    std::vector<int> events_;
    std::vector<std::string> eventNames_;
    std::once_flag initFlag_;
};

#endif
