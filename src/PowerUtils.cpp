#include "PowerUtils.hpp"
#include <fcntl.h>      // open
#include <unistd.h>     // write, close, pread
#include <charconv>
#include <array>
#include <thread>
#include <string>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <glob.h>

namespace PowerUtils {

    CpuManager& CpuManager::getInstance() {
        static CpuManager instance;
        return instance;
    }

    static int readIntFile(const char* path) {
        FILE* f = fopen(path, "r");
        if (!f) return -1;
        int val = -1;
        if (fscanf(f, "%d", &val) != 1) val = -1;
        fclose(f);
        return val;
    }

    void CpuManager::init() {
        int cpuCount = std::thread::hardware_concurrency();

        m_freqFds.reserve(cpuCount);
        m_cpuToUncoreDomain.assign(cpuCount, -1);

        char pathBuffer[96];

        for (int i = 0; i < cpuCount; ++i) {
            snprintf(pathBuffer, sizeof(pathBuffer), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_max_freq", i);
            int fd = open(pathBuffer, O_WRONLY);
            if (fd >= 0) m_freqFds.push_back(fd);
        }

        // Discover uncore-frequency domains (typically one per socket/package)
        // and, separately, the physical_package_id of every logical CPU, so a
        // caller can later attribute a given CPU's activity to the matching
        // uncore domain. The two are cross-referenced by package id: an
        // uncore domain's directory encodes its package index in its own
        // name ("package_<NN>_die_<MM>"), and cpuX's package id comes from
        // its own topology file -- both are read independently rather than
        // assumed to agree with any particular enumeration order.
        glob_t g{};
        glob("/sys/devices/system/cpu/intel_uncore_frequency/package_*_die_*",
             GLOB_NOSORT, nullptr, &g);

        for (size_t i = 0; i < g.gl_pathc; ++i) {
            std::string dirPath = g.gl_pathv[i];
            std::string maxPath = dirPath + "/max_freq_khz";

            int maxFd = open(maxPath.c_str(), O_WRONLY);
            if (maxFd < 0) continue;

            // Parse the package index out of ".../package_00_die_00".
            int pkg = -1;
            size_t pos = dirPath.find("package_");
            if (pos != std::string::npos) {
                pkg = std::atoi(dirPath.c_str() + pos + std::strlen("package_"));
            }

            m_uncoreMaxFds.push_back(maxFd);
            if (pkg >= 0) {
                if (static_cast<size_t>(pkg) >= m_uncoreMaxFdsBySocket.size()) {
                    m_uncoreMaxFdsBySocket.resize(pkg + 1);
                }
                m_uncoreMaxFdsBySocket[pkg].push_back(maxFd);
            }
        }
        globfree(&g);

        for (int i = 0; i < cpuCount; ++i) {
            snprintf(pathBuffer, sizeof(pathBuffer), "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", i);
            int pkg = readIntFile(pathBuffer);
            if (pkg >= 0 && static_cast<size_t>(pkg) < m_uncoreMaxFdsBySocket.size()) {
                m_cpuToUncoreDomain[i] = pkg;
            }
            // else: package id unreadable, or no uncore domain was found for
            // it (e.g. no intel_uncore_frequency sysfs at all) -- leave -1.
        }
    }

    void CpuManager::setGovernor(const char* governor) {
    }

    void CpuManager::setCpuFrequency(double freqKHz) {
        uint64_t val = static_cast<uint64_t>(freqKHz);
        std::array<char, 16> buffer;
        auto [ptr, ec] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), val);
        if (ec == std::errc()) {
            size_t len = ptr - buffer.data();            
            for (int fd : m_freqFds) {
                write(fd, buffer.data(), len);
            }
        }
    }

    void CpuManager::setUncoreFrequency(double freqKHz) {
        uint64_t val = static_cast<uint64_t>(freqKHz);
        std::array<char, 16> buffer;
        auto [ptr, ec] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), val);
        if (ec != std::errc()) return;
        size_t len = ptr - buffer.data();

        for (int fd : m_uncoreMaxFds) write(fd, buffer.data(), len);
    }

    void CpuManager::setUncoreFrequency(int socketIndex, double freqKHz) {
        if (socketIndex < 0 || static_cast<size_t>(socketIndex) >= m_uncoreMaxFdsBySocket.size()) return;

        uint64_t val = static_cast<uint64_t>(freqKHz);
        std::array<char, 16> buffer;
        auto [ptr, ec] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), val);
        if (ec != std::errc()) return;
        size_t len = ptr - buffer.data();

        for (int fd : m_uncoreMaxFdsBySocket[socketIndex]) write(fd, buffer.data(), len);
    }

    int CpuManager::getUncoreDomainCount() const {
        return static_cast<int>(m_uncoreMaxFdsBySocket.size());
    }

    int CpuManager::uncoreDomainForCpu(int cpuId) const {
        if (cpuId < 0 || static_cast<size_t>(cpuId) >= m_cpuToUncoreDomain.size()) return -1;
        return m_cpuToUncoreDomain[cpuId];
    }
}
