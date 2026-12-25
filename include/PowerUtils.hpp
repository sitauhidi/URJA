#pragma once
#include <vector>
#include <string>

namespace PowerUtils {

    class CpuManager {
    public:
        static CpuManager& getInstance();

        void init();

        void setGovernor(const char* governor);
        void setCpuFrequency(double freqKHz);

        // Applies to every uncore domain (every socket/die) uniformly.
        void setUncoreFrequency(double freqKHz);

        // Applies to exactly one uncore domain (0-indexed, in the order
        // discovered by init() -- see m_uncoreMaxFdsBySocket). No-op if
        // socketIndex is out of range (e.g. hardware exposes fewer domains
        // than the caller expects).
        void setUncoreFrequency(int socketIndex, double freqKHz);

        // Number of independently-controllable uncore domains found at
        // init() (typically one per socket). 0 if the
        // intel_uncore_frequency sysfs interface wasn't found at all.
        int getUncoreDomainCount() const;

        // Maps a logical CPU id to its uncore-domain index (matching the
        // indexing used by setUncoreFrequency(int, double) /
        // getUncoreDomainCount()), read from
        // /sys/devices/system/cpu/cpu<N>/topology/physical_package_id at
        // init() time. Returns -1 if the CPU id is out of range or its
        // package id couldn't be read.
        int uncoreDomainForCpu(int cpuId) const;

    private:
        CpuManager() = default;

        std::vector<int> m_freqFds;
        std::vector<int> m_uncoreMaxFds;                      // flat: every domain's fd(s), for the all-domains overload
        std::vector<std::vector<int>> m_uncoreMaxFdsBySocket; // grouped by domain index
        std::vector<int> m_cpuToUncoreDomain;                 // index by logical CPU id
    };
}
