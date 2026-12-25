#include "SLBDVFSController.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <iostream>
#include <sstream>
#include <algorithm>
#include <cmath>
#include <limits>
#include <glob.h>
#include <sched.h>

#define LIKELY(x)      __builtin_expect(!!(x), 1)
#define UNLIKELY(x)    __builtin_expect(!!(x), 0)

static std::string getEnv(const char* name, const char* defaultVal = nullptr) {
    const char* val = std::getenv(name);
    if (!val) {
        if (defaultVal) return std::string(defaultVal);
        throw std::runtime_error(std::string("Missing Env Var: ") + name);
    }
    return std::string(val);
}

static std::vector<uint64_t> parsePstates(const std::string& s) {
    std::vector<uint64_t> out;
    std::istringstream iss(s);
    std::string token;
    while (std::getline(iss, token, ',')) {
        if (!token.empty()) out.push_back(std::stoull(token));
    }
    return out;
}

static std::vector<double> parseDoubles(const std::string& s) {
    std::vector<double> out;
    std::istringstream iss(s);
    std::string token;
    while (std::getline(iss, token, ',')) {
        if (!token.empty()) out.push_back(std::stod(token));
    }
    return out;
}

static double readNumber(const std::string& path) {
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return 0.0;
    double v = 0.0;
    if (fscanf(f, "%lf", &v) != 1) v = 0.0;
    fclose(f);
    return v;
}

static std::string readLine(const std::string& path) {
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return "";
    char buf[128] = "";
    if (!fgets(buf, sizeof(buf), f)) buf[0] = '\0';
    fclose(f);
    std::string s(buf);
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
    return s;
}

// Reads the "processor" field (field 39, 1-indexed) out of /proc/<tid>/stat
// -- the CPU this thread last ran on. Skips past the "(comm)" field by
// searching for the LAST ')', since comm can itself contain spaces/parens.
// Returns -1 on any failure (missing file, unexpected format, etc).
static int readCurrentCpu(pid_t tid) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", tid);
    FILE* f = fopen(path, "r");
    if (!f) return -1;

    char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n == 0) return -1;
    buf[n] = '\0';

    char* rparen = strrchr(buf, ')');
    if (!rparen) return -1;

    char* p = rparen + 1;
    char* saveptr = nullptr;
    char* tok = strtok_r(p, " ", &saveptr);
    int idx = 3; // token right after "(comm)" is field 3 ("state")
    while (tok && idx < 39) {
        tok = strtok_r(nullptr, " ", &saveptr);
        idx++;
    }
    if (!tok || idx != 39) return -1;
    return std::atoi(tok);
}

// Which socket a thread's counters belong to, looked up once per thread. A
// thread pinned within one socket -- every OpenMP thread under any
// OMP_PROC_BIND/OMP_PLACES binding on persia -- maps exactly from its
// affinity mask and never needs another lookup. A thread allowed on several
// sockets (no binding, e.g. PARSEC's pthread apps) is attributed to the
// socket it is on when first seen; it can migrate later, so these are
// counted and reported. Re-reading /proc/<tid>/stat for every thread every
// interval instead cost 1280 file reads per second at 128 threads and 10 Hz.
int SLBDVFSController::resolveDomainForTid(pid_t tid) {
    if (domain_count_ <= 1) return 0;
    auto it = tid_domain_.find(tid);
    if (it != tid_domain_.end()) return it->second;

    int domain = -1;
    bool confined = false;
    cpu_set_t mask;
    CPU_ZERO(&mask);
    if (sched_getaffinity(tid, sizeof(mask), &mask) == 0) {
        confined = true;
        for (int cpu = 0; cpu < CPU_SETSIZE && confined; ++cpu) {
            if (!CPU_ISSET(cpu, &mask)) continue;
            const int d = power_.uncoreDomainForCpu(cpu);
            if (d < 0) continue;
            if (domain < 0) domain = d;
            else if (d != domain) confined = false;
        }
    }
    if (!confined || domain < 0 || domain >= domain_count_) {
        const int cpu = readCurrentCpu(tid);
        const int d = cpu >= 0 ? power_.uncoreDomainForCpu(cpu) : -1;
        domain = (d >= 0 && d < domain_count_) ? d : 0;
        unconfined_threads_++;
    }
    tid_domain_[tid] = domain;
    return domain;
}

// Maps RAPL zones to domains (package-K -> domain K) and reads each
// package's power limit. Energy labels from RaplSysfsMonitor look like
// INTEL-RAPL-<zone>-PACKAGE and INTEL-RAPL-<zone>-<sub>-DRAM.
void SLBDVFSController::initRapl() {
    cap_w_.assign(domain_count_, 0.0);
    glob_t g{};
    glob("/sys/class/powercap/intel-rapl:*", 0, nullptr, &g);
    for (size_t i = 0; i < g.gl_pathc; ++i) {
        const std::string dir = g.gl_pathv[i];
        const std::string leaf = dir.substr(dir.find_last_of('/') + 1);  // intel-rapl:N
        if (std::count(leaf.begin(), leaf.end(), ':') != 1) continue;
        int zone = std::atoi(leaf.c_str() + leaf.find(':') + 1);
        int pkg = -1;
        if (std::sscanf(readLine(dir + "/name").c_str(), "package-%d", &pkg) != 1) continue;
        const int d = domain_count_ > 1 ? pkg : 0;
        if (d < 0 || d >= domain_count_) continue;
        zone_to_domain_[zone] = d;
        const double cap = readNumber(dir + "/constraint_0_power_limit_uw") / 1e6;
        if (cap > 0.0) cap_w_[d] = domain_count_ > 1 ? cap : cap_w_[d] + cap;
    }
    globfree(&g);
    const char* override_cap = std::getenv("URJA_SLB_PKG_CAP_W");
    if (override_cap) std::fill(cap_w_.begin(), cap_w_.end(), std::stod(override_cap));
}

SLBDVFSController::SLBDVFSController() : power_(PowerUtils::CpuManager::getInstance()) {
    try {
        core_pstates_khz_ = parsePstates(getEnv("URJA_SLB_CORE_PSTATES"));
        if (core_pstates_khz_.size() < 2) {
            throw std::runtime_error("URJA_SLB_CORE_PSTATES needs at least 2 P-states (P_0..P_n)");
        }

        uncore_pstates_khz_ = parsePstates(getEnv("URJA_SLB_UNCORE_PSTATES"));
        if (uncore_pstates_khz_.empty()) {
            throw std::runtime_error("URJA_SLB_UNCORE_PSTATES needs at least 1 P-state");
        }
        auto strictlyDescending = [](const std::vector<uint64_t>& v) {
            return std::adjacent_find(v.begin(), v.end(), std::less_equal<uint64_t>()) == v.end();
        };
        if (!strictlyDescending(core_pstates_khz_)) {
            throw std::runtime_error("URJA_SLB_CORE_PSTATES must be strictly descending (P_0 highest .. P_n lowest)");
        }
        if (!strictlyDescending(uncore_pstates_khz_)) {
            throw std::runtime_error("URJA_SLB_UNCORE_PSTATES must be strictly descending (highest .. lowest)");
        }

        // Defaults are raw encodings for Sapphire Rapids (this PAPI build has
        // no named SPR core events), verified on persia with a pointer chase:
        //   MEMORY_ACTIVITY.STALLS_L3_MISS (0x47/0x09/cmask 9): ~0.75 of cycles
        //     on DRAM, 0 on L3 hits, 0 on a compute loop.
        //   MEMORY_ACTIVITY.STALLS_L2_MISS (0x47/0x05/cmask 5): ~0.95 on DRAM,
        //     ~0.87 on L3 hits, 0 on a compute loop.
        // A hit in the other socket's cache shows up in STALLS_L3_MISS (0.76,
        // ~427 cycles/load) even though no DRAM is involved.
        stall_event_            = getEnv("URJA_SLB_STALL_EVENT", "perf_raw::r09000947");
        uncore_stall_event_     = getEnv("URJA_SLB_UNCORE_STALL_EVENT", "perf_raw::r05000547");
        ref_cyc_event_          = getEnv("URJA_SLB_REF_CYC_EVENT", "ix86arch::UNHALTED_REFERENCE_CYCLES");
        // MEM_LOAD_L3_MISS_RETIRED (0xD3) with umasks OR'ed: 0x0f = local DRAM
        // + remote DRAM + remote HITM + remote FWD (every load that missed
        // L3), 0x0e = the remote ones. Verified on persia: a remote-socket
        // DRAM chase and a hit in the other socket's cache both read ~0.94
        // per load on each; a local chase reads 0.94 / 0.
        miss_loads_event_       = getEnv("URJA_SLB_MISS_LOADS_EVENT", "perf_raw::r0fd3");
        remote_loads_event_     = getEnv("URJA_SLB_REMOTE_LOADS_EVENT", "perf_raw::r0ed3");
        beta_                   = std::stod(getEnv("URJA_SLB_BETA", "0.05"));
        const std::string obj   = getEnv("URJA_SLB_OBJECTIVE", "energy");
        if (obj != "edp" && obj != "energy") {
            throw std::runtime_error("URJA_SLB_OBJECTIVE must be 'energy' or 'edp'");
        }
        objective_edp_          = obj == "edp";
        min_gain_               = std::stod(getEnv("URJA_SLB_MIN_GAIN", "0.02"));
        dry_run_                = getEnv("URJA_SLB_DRY_RUN", "0") == "1";
        ema_alpha_              = std::stod(getEnv("URJA_SLB_EMA_ALPHA", "0.3"));
        ipc_max_ref_            = std::stod(getEnv("URJA_SLB_IPC_MAX_REF", "4.0"));
        corrector_margin_       = std::stod(getEnv("URJA_SLB_CORRECTOR_MARGIN", "0.5"));
        warmup_intervals_       = std::stoi(getEnv("URJA_SLB_WARMUP_INTERVALS", "3"));
        phase_ips_threshold_    = std::stod(getEnv("URJA_SLB_PHASE_IPS_THRESHOLD", "0.3"));
        phase_stall_threshold_  = std::stod(getEnv("URJA_SLB_PHASE_STALL_THRESHOLD", "0.15"));
        phase_persist_          = std::max(1, std::stoi(getEnv("URJA_SLB_PHASE_PERSIST", "2")));
        phase_holdoff_          = std::max(0, std::stoi(getEnv("URJA_SLB_PHASE_HOLDOFF", "10")));
        min_domain_share_       = std::stod(getEnv("URJA_SLB_MIN_DOMAIN_SHARE", "0.05"));
        // Shares of latency that scale with uncore frequency, measured on
        // persia with helper-urja/uncore_latency_test.c (pointer chase at
        // pinned uncore 0.8-2.3 GHz): L3 hit 24.6 ns at 2.3 GHz (~70%),
        // local DRAM 100.5 ns (~30%), remote-socket DRAM 151.4 ns (~37%,
        // with both sockets' uncore moved together).
        kappa_l3_               = std::clamp(std::stod(getEnv("URJA_SLB_L3_UNCORE_FRAC", "0.7")), 0.0, 1.0);
        kappa_dram_             = std::clamp(std::stod(getEnv("URJA_SLB_DRAM_UNCORE_FRAC", "0.3")), 0.0, 1.0);
        kappa_remote_           = std::clamp(std::stod(getEnv("URJA_SLB_REMOTE_UNCORE_FRAC", "0.37")), 0.0, 1.0);

        // Power model coefficients, fitted by helper-urja/power_calib/fit_power.py.
        const std::vector<double> a = parseDoubles(getEnv("URJA_SLB_PWR_UNCORE", "0,0,0"));
        const std::vector<double> b = parseDoubles(getEnv("URJA_SLB_PWR_CORE", "0,0"));
        if (a.size() != 3 || b.size() != 2) {
            throw std::runtime_error("URJA_SLB_PWR_UNCORE needs 3 coefficients and URJA_SLB_PWR_CORE 2");
        }
        std::copy(a.begin(), a.end(), pa_);
        std::copy(b.begin(), b.end(), pb_);

        const double sysfs_base = readNumber("/sys/devices/system/cpu/cpu0/cpufreq/base_frequency");
        base_khz_ = std::stod(getEnv("URJA_SLB_BASE_KHZ", sysfs_base > 0.0
            ? std::to_string(static_cast<long long>(sysfs_base)).c_str() : "0"));
        if (base_khz_ <= 0.0) {
            throw std::runtime_error("base frequency unknown: set URJA_SLB_BASE_KHZ (rate of the reference-cycles counter, kHz)");
        }

        int interval_ms = std::stoi(getEnv("URJA_INTERVAL_MS", "500"));
        if (interval_ms <= 0) interval_ms = 500;
        interval_s_ = interval_ms / 1000.0;

        power_.init();
        power_.setGovernor("userspace");

        // Uncore actuation needs a real choice (>1 P-state) AND at least one
        // controllable hardware domain. domain_count_ is the number of
        // independent decisions: the hardware domain count when > 0, else a
        // single whole-node bucket.
        const int hw_domains = power_.getUncoreDomainCount();
        uncore_actuation_enabled_ = uncore_pstates_khz_.size() > 1 && hw_domains > 0;
        domain_count_ = hw_domains > 0 ? hw_domains : 1;

        sums_.assign(domain_count_, Counters{});
        delivered_ratio_.assign(core_pstates_khz_.size(), 1.0);
        current_uncore_index_by_domain_.assign(domain_count_, 0);
        probe_uncore_index_.assign(domain_count_, 0);
        ema_cf_.assign(domain_count_, 1.0);
        ema_uf_.assign(domain_count_, 0.0);
        ema_mf_.assign(domain_count_, 0.0);
        ema_rho_.assign(domain_count_, 0.0);
        activity_.assign(domain_count_, 1.0);
        dram_w_.assign(domain_count_, 0.0);
        pkg_uj_.assign(domain_count_, 0);
        dram_uj_.assign(domain_count_, 0);
        initRapl();

        setCore(0);
        for (int d = 0; d < domain_count_; ++d) setUncore(d, 0);

    } catch (const std::exception& e) {
        std::cerr << "[SLBDVFSController] Init failed: " << e.what() << std::endl;
        throw;
    }
}

void SLBDVFSController::setCore(size_t index) {
    if (index != current_core_index_) core_changed_ = true;
    current_core_index_ = index;
    if (!dry_run_) power_.setCpuFrequency(core_pstates_khz_[index]);
}

void SLBDVFSController::setUncore(int domain, size_t index) {
    current_uncore_index_by_domain_[domain] = index;
    if (!uncore_actuation_enabled_ || dry_run_) return;
    if (domain_count_ > 1) {
        power_.setUncoreFrequency(domain, uncore_pstates_khz_[index]);
    } else {
        power_.setUncoreFrequency(uncore_pstates_khz_[index]);
    }
}

// One interval at P_0 with each socket's uncore where it is, to re-measure
// the corrector's baseline IPS and the all-core turbo limit. Probing at max
// uncore instead would measure a lower turbo/power-limited core frequency
// than the chosen (lower) uncore setting actually allows.
void SLBDVFSController::startProbe() {
    if (current_core_index_ != 0) setCore(0);
    probe_uncore_index_ = current_uncore_index_by_domain_;
    probe_pending_ = true;
    intervals_since_probe_ = 0;
}

void SLBDVFSController::logLine(const char* timestamp, const LogTag tag, const std::string& message) {
    printf("[URJA][%s][%s]> %s\n", timestamp, toString(tag), message.c_str());
}

void SLBDVFSController::logParams(const char* timestamp, const LogTag tag,
                                   const std::vector<std::pair<std::string, long long>>& kvPairs) {
    if (tag == LogTag::ENERGY) {
        for (const auto& kv : kvPairs) {
            const std::string& l = kv.first;  // INTEL-RAPL-<zone>[-<sub>]-PACKAGE|DRAM
            if (l.compare(0, 11, "INTEL-RAPL-") != 0) continue;
            const bool pkg = l.size() > 8 && l.compare(l.size() - 8, 8, "-PACKAGE") == 0;
            const bool dram = l.size() > 5 && l.compare(l.size() - 5, 5, "-DRAM") == 0;
            if (!pkg && !dram) continue;
            auto it = zone_to_domain_.find(std::atoi(l.c_str() + 11));
            if (it == zone_to_domain_.end()) continue;
            (pkg ? pkg_uj_ : dram_uj_)[it->second] += kv.second;
            saw_energy_ = true;
        }
    }
    printf("[URJA][%s][%s]> ", timestamp, toString(tag));
    for (size_t i = 0; i < kvPairs.size(); ++i) {
        printf("%s: %lld", kvPairs[i].first.c_str(), kvPairs[i].second);
        if (i < kvPairs.size() - 1) printf(", ");
    }
    printf("\n");
}

void SLBDVFSController::logParams(const char* timestamp, const LogTag tag,
                                   pid_t tid, pthread_t pthreadId,
                                   const std::vector<std::pair<std::string, long long>>& kvPairs) {
    if (tag == LogTag::MONITOR) return;

    Counters& s = sums_[resolveDomainForTid(tid)];

    for (const auto& kv : kvPairs) {
        if (UNLIKELY(kv.first.empty())) continue;
        if      (kv.first == stall_event_)        { s.mem_stall += kv.second; saw_stall_event_ = true; }
        else if (kv.first == uncore_stall_event_) { s.l2_stall  += kv.second; saw_uncore_stall_event_ = true; }
        else if (kv.first == ref_cyc_event_)      { s.ref       += kv.second; saw_ref_cyc_ = true; }
        else if (kv.first == "PAPI_TOT_CYC") s.cyc    += kv.second;
        else if (kv.first == "PAPI_TOT_INS") s.ins    += kv.second;
        else if (kv.first == miss_loads_event_)   s.miss_loads   += kv.second;
        else if (kv.first == remote_loads_event_) s.remote_loads += kv.second;
        // unknown/extra counters are ignored rather than crashing on an
        // unexpected URJA_PAPI_EVENTS list.
    }
    current_timestamp_ = timestamp;
}

// DRAM-level time (local DRAM, plus remote DRAM and other-node cache hits)
// at (fu, fu_other) relative to the reference point. Remote accesses cross
// both sockets' meshes, so their uncore-scaled share follows the mean of the
// two sockets' 1/f_uncore.
double SLBDVFSController::dramScale(double rho, double fu, double fu_other) const {
    const double fu_ref = static_cast<double>(uncore_pstates_khz_[0]);
    return (1.0 - rho) * ((1.0 - kappa_dram_) + kappa_dram_ * (fu_ref / fu))
         + rho * ((1.0 - kappa_remote_) + kappa_remote_ * 0.5 * (fu_ref / fu + fu_ref / fu_other));
}

double SLBDVFSController::timeRatio(double cf, double uf, double mf, double rho, double f,
                                    double fu, double fu_other) const {
    const double f_ref = static_cast<double>(core_pstates_khz_[0]);
    const double fu_ref = static_cast<double>(uncore_pstates_khz_[0]);
    return cf * (f_ref / f)
         + uf * ((1.0 - kappa_l3_) * (f_ref / f) + kappa_l3_ * (fu_ref / fu))
         + mf * dramScale(rho, fu, fu_other);
}

double SLBDVFSController::otherUncoreKhz(int d, const std::vector<size_t>& ui) const {
    if (domain_count_ <= 1) return static_cast<double>(uncore_pstates_khz_[ui[0]]);
    double sum = 0.0;
    for (int o = 0; o < domain_count_; ++o) {
        if (o != d) sum += static_cast<double>(uncore_pstates_khz_[ui[o]]);
    }
    return sum / (domain_count_ - 1);
}

double SLBDVFSController::uncorePowerW(double fu) const { return pa_[0] + pa_[1] * fu + pa_[2] * fu * fu; }
double SLBDVFSController::corePowerW(double f) const { return pb_[0] * f + pb_[1] * f * f * f; }

double SLBDVFSController::capGHz(int d, double fu) const {
    const double cap = cap_w_[d];
    const double k = activity_[d];
    constexpr double kNoLimit = 1e9;
    if (cap <= 0.0 || k <= 0.0 || (pb_[0] <= 0.0 && pb_[1] <= 0.0)) return kNoLimit;
    double lo = 0.0, hi = 10.0;
    if (uncorePowerW(fu) + k * corePowerW(hi) <= cap) return kNoLimit;
    for (int i = 0; i < 40; ++i) {
        const double mid = 0.5 * (lo + hi);
        (uncorePowerW(fu) + k * corePowerW(mid) <= cap ? lo : hi) = mid;
    }
    return lo;
}

double SLBDVFSController::deliveredKhz(int d, size_t ci, size_t ui,
                                       const std::vector<std::vector<double>>& cap_khz) const {
    const double req = static_cast<double>(core_pstates_khz_[ci]);
    const double top = std::min(f_limit_khz_ > 0.0 ? f_limit_khz_ : static_cast<double>(core_pstates_khz_[0]),
                                cap_khz[d][ui]);
    return std::min(req * delivered_ratio_[ci], top);
}

SLBDVFSController::Eval SLBDVFSController::evaluate(size_t ci, const std::vector<size_t>& ui,
                                                    const std::vector<double>& share,
                                                    const std::vector<std::vector<double>>& cap_khz) const {
    Eval e;
    for (int d = 0; d < domain_count_; ++d) {
        const double f = deliveredKhz(d, ci, ui[d], cap_khz);
        const double fu = static_cast<double>(uncore_pstates_khz_[ui[d]]);
        if (share[d] >= min_domain_share_) {
            e.t = std::max(e.t, timeRatio(ema_cf_[d], ema_uf_[d], ema_mf_[d], ema_rho_[d], f, fu,
                                          otherUncoreKhz(d, ui)));
        }
        e.p += uncorePowerW(fu / 1e6) + activity_[d] * corePowerW(f / 1e6) + dram_w_[d];
    }
    return e;
}

// Splits one domain's cycles into compute / L3 / DRAM and projects the time
// of the same work to the reference point (P_0, highest uncore P-state),
// inverting the latency model in timeRatio() for each part.
SLBDVFSController::Decomposition SLBDVFSController::decompose(
        const Counters& c, double f_requested_khz, double fu_cur_khz, double fu_other_khz) const {
    Decomposition out;
    if (c.cyc <= 0) return out;
    const double cyc = static_cast<double>(c.cyc);
    const double f_ref_khz = static_cast<double>(core_pstates_khz_[0]);
    const double fu_ref_khz = static_cast<double>(uncore_pstates_khz_[0]);

    out.f_eff = (!ref_cyc_missing_ && c.ref > 0)
        ? cyc / static_cast<double>(c.ref) * base_khz_
        : f_requested_khz;
    out.rho = c.miss_loads > 0
        ? std::clamp(static_cast<double>(c.remote_loads) / static_cast<double>(c.miss_loads), 0.0, 1.0)
        : 0.0;

    double m, u;
    if (use_fallback_ipc_model_) {
        const double ipc = static_cast<double>(c.ins) / cyc;
        m = std::clamp(1.0 - ipc / ipc_max_ref_, 0.0, 1.0);
        u = 0.0;
    } else {
        m = std::clamp(static_cast<double>(c.mem_stall) / cyc, 0.0, 1.0);
        u = uncore_signal_missing_ ? 0.0
            : std::clamp(static_cast<double>(c.l2_stall - c.mem_stall) / cyc, 0.0, 1.0 - m);
    }
    const double comp = std::max(0.0, 1.0 - m - u);
    out.stall_frac = m + u;

    const double hz_cur = out.f_eff * 1e3;
    out.t_cur = cyc / hz_cur;
    const double a_c = comp * cyc / (f_ref_khz * 1e3);
    const double a_u = u * cyc / hz_cur
        / ((1.0 - kappa_l3_) * (f_ref_khz / out.f_eff) + kappa_l3_ * (fu_ref_khz / fu_cur_khz));
    const double a_m = m * cyc / hz_cur / dramScale(out.rho, fu_cur_khz, fu_other_khz);
    out.t_ref = a_c + a_u + a_m;
    if (out.t_ref > 0.0) {
        out.cf = a_c / out.t_ref;
        out.uf = a_u / out.t_ref;
        out.mf = a_m / out.t_ref;
    }
    return out;
}

void SLBDVFSController::process() {
    intervals_seen_++;
    if (UNLIKELY(intervals_seen_ == warmup_intervals_ + 1)) {
        if (!saw_stall_event_) {
            use_fallback_ipc_model_ = true;
            fprintf(stderr,
                "[URJA][%s][SLBDVFS][WARN]> %s never observed -- falling back to the IPC-deficit "
                "stall model with uncore held at max. Add it to URJA_PAPI_EVENTS, or set "
                "URJA_SLB_STALL_EVENT to a DRAM-stall counter this CPU supports.\n",
                current_timestamp_.c_str(), stall_event_.c_str());
        }
        if (!saw_uncore_stall_event_) {
            uncore_signal_missing_ = true;
            fprintf(stderr,
                "[URJA][%s][SLBDVFS][WARN]> %s never observed -- uncore held at max. Add it to "
                "URJA_PAPI_EVENTS, or set URJA_SLB_UNCORE_STALL_EVENT.\n",
                current_timestamp_.c_str(), uncore_stall_event_.c_str());
        }
        if (!saw_ref_cyc_) {
            ref_cyc_missing_ = true;
            fprintf(stderr,
                "[URJA][%s][SLBDVFS][WARN]> %s never observed -- assuming requested frequencies "
                "are delivered, which is wrong under all-core turbo and power limits.\n",
                current_timestamp_.c_str(), ref_cyc_event_.c_str());
        }
        if (!saw_energy_) {
            fprintf(stderr,
                "[URJA][%s][SLBDVFS][WARN]> no RAPL package energy seen -- the power model runs "
                "with a fixed activity factor of 1.\n", current_timestamp_.c_str());
        }
    }

    if (UNLIKELY(unconfined_threads_ > unconfined_reported_)) {
        fprintf(stderr,
            "[URJA][%s][SLBDVFS][WARN]> %d thread(s) are not pinned within one socket; each is "
            "attributed to the socket it was on when first seen and may migrate later. Bind threads "
            "(e.g. OMP_PROC_BIND/OMP_PLACES, numactl --cpunodebind) for exact per-socket accounting.\n",
            current_timestamp_.c_str(), unconfined_threads_);
        unconfined_reported_ = unconfined_threads_;
    }

    Counters g;
    for (const auto& s : sums_) {
        g.cyc += s.cyc; g.ins += s.ins; g.ref += s.ref;
        g.mem_stall += s.mem_stall; g.l2_stall += s.l2_stall;
        g.miss_loads += s.miss_loads; g.remote_loads += s.remote_loads;
    }

    // Energy this interval (all sockets): feeds the run-average power even
    // when the program is idle.
    double interval_j = 0.0;
    for (int d = 0; d < domain_count_; ++d) interval_j += (pkg_uj_[d] + dram_uj_[d]) / 1e6;
    if (saw_energy_) { cum_energy_j_ += interval_j; cum_time_s_ += interval_s_; }

    if (UNLIKELY(g.cyc <= 0 || g.ins <= 0)) {
        printf("[URJA][%s][SLBDVFS][AGGREGATED]> IDLE (no counter data this interval)\n",
               current_timestamp_.c_str());
        std::fill(sums_.begin(), sums_.end(), Counters{});
        std::fill(pkg_uj_.begin(), pkg_uj_.end(), 0);
        std::fill(dram_uj_.begin(), dram_uj_.end(), 0);
        return;
    }

    const bool uncore_controlled = uncore_actuation_enabled_ && !uncore_signal_missing_ && !use_fallback_ipc_model_;
    const double f_requested = static_cast<double>(core_pstates_khz_[current_core_index_]);

    // --- Per-domain and global decomposition ---
    std::vector<Decomposition> dec(domain_count_);
    std::vector<double> share(domain_count_, 0.0);
    double t_cur = 0.0, t_ref = 0.0, stall_w = 0.0;
    for (int d = 0; d < domain_count_; ++d) {
        const double fu_cur = static_cast<double>(uncore_pstates_khz_[current_uncore_index_by_domain_[d]]);
        dec[d] = decompose(sums_[d], f_requested, fu_cur,
                           otherUncoreKhz(d, current_uncore_index_by_domain_));
        share[d] = static_cast<double>(sums_[d].cyc) / static_cast<double>(g.cyc);
        t_cur += dec[d].t_cur;
        t_ref += dec[d].t_ref;
        stall_w += dec[d].stall_frac * share[d];
    }
    const double f_eff = (!ref_cyc_missing_ && g.ref > 0)
        ? static_cast<double>(g.cyc) / static_cast<double>(g.ref) * base_khz_ : f_requested;
    const double ipc = static_cast<double>(g.ins) / static_cast<double>(g.cyc);
    const double ips = static_cast<double>(g.ins) / interval_s_;
    // IPS the same work would reach at the reference point; comparing this
    // (rather than raw IPS) keeps the controller's own frequency changes from
    // looking like phase changes.
    const double ips_ref_est = t_ref > 0.0 ? ips * t_cur / t_ref : ips;

    const bool settled = !core_changed_;
    core_changed_ = false;

    // --- Power model: activity factor and DRAM power, per socket ---
    // Every socket with energy data gets its own k, including idle ones (no
    // thread cycles; their core frequency is taken as the request, capped at
    // the turbo limit). Leaving an idle socket at k = 1 made the model charge
    // it a full socket's core power for every core step up.
    std::vector<double> pkg_w(domain_count_, 0.0);
    for (int d = 0; d < domain_count_; ++d) {
        pkg_w[d] = pkg_uj_[d] / 1e6 / interval_s_;
        if (!saw_energy_) continue;
        const double fu_ghz = uncore_pstates_khz_[current_uncore_index_by_domain_[d]] / 1e6;
        const double f_d = sums_[d].cyc > 0 ? dec[d].f_eff
            : std::min(f_requested, f_limit_khz_ > 0.0 ? f_limit_khz_ : f_requested);
        const double g_core = corePowerW(f_d / 1e6);
        if (settled && g_core > 1e-6) {
            const double k = std::clamp((pkg_w[d] - uncorePowerW(fu_ghz)) / g_core, 0.0, 5.0);
            activity_[d] = ema_alpha_ * k + (1.0 - ema_alpha_) * activity_[d];
        }
        const double dw = dram_uj_[d] / 1e6 / interval_s_;
        dram_w_[d] = dram_w_[d] > 0.0 ? ema_alpha_ * dw + (1.0 - ema_alpha_) * dram_w_[d] : dw;
    }

    // Power-limited core frequency per (domain, uncore P-state), kHz.
    std::vector<std::vector<double>> cap_khz(domain_count_, std::vector<double>(uncore_pstates_khz_.size()));
    for (int d = 0; d < domain_count_; ++d) {
        for (size_t ui = 0; ui < uncore_pstates_khz_.size(); ++ui) {
            cap_khz[d][ui] = capGHz(d, uncore_pstates_khz_[ui] / 1e6) * 1e6;
        }
    }
    // Is the current operating point limited by the power cap (per the model)?
    bool cap_limited = false;
    double top_now = std::numeric_limits<double>::infinity();
    for (int d = 0; d < domain_count_; ++d) {
        if (share[d] < min_domain_share_) continue;
        const double c = cap_khz[d][current_uncore_index_by_domain_[d]];
        top_now = std::min(top_now, c);
        if (c < dec[d].f_eff * 1.03) cap_limited = true;
    }

    // --- Learn what each core request actually delivers ---
    // Skipped in the interval right after a P-state change (part of it ran
    // at the old frequency) and during probes. A request below every limit
    // teaches its delivered/requested ratio; P_0 teaches the all-core turbo
    // limit, unless the power cap is what's holding it.
    if (settled && have_prev_phase_sample_ && !probe_pending_ && !ref_cyc_missing_ && g.ref > 0) {
        const double limit = std::min(f_limit_khz_ > 0.0 ? f_limit_khz_ : static_cast<double>(core_pstates_khz_[0]), top_now);
        if (f_requested < 0.97 * limit) {
            double& r = delivered_ratio_[current_core_index_];
            r = std::clamp(0.7 * r + 0.3 * (f_eff / f_requested), 0.5, 1.05);
        } else if (current_core_index_ == 0 && !cap_limited) {
            f_limit_khz_ = f_limit_khz_ > 0.0 ? 0.7 * f_limit_khz_ + 0.3 * f_eff : f_eff;
        }
    }

    // --- Phase-change detection ---
    // Each interval is compared with a running reference of the current phase.
    // A change must persist for phase_persist_ intervals, and probes are at
    // least phase_holdoff_ intervals apart: comparing only with the previous
    // interval fired 133 times in ~460 intervals on NPB mg.D, each costing a
    // probe and two frequency switches.
    const bool first_sample = !have_prev_phase_sample_;
    bool phase_change = false;
    intervals_since_probe_++;
    if (first_sample) {
        phase_ref_ips_ = ips_ref_est;
        phase_ref_stall_ = stall_w;
    } else if (!probe_pending_ && phase_ref_ips_ > 0.0 && ips_ref_est > 0.0) {
        const double ratio = ips_ref_est / phase_ref_ips_;
        const bool deviates = ratio > 1.0 + phase_ips_threshold_
                           || ratio < 1.0 / (1.0 + phase_ips_threshold_)
                           || std::fabs(stall_w - phase_ref_stall_) > phase_stall_threshold_;
        if (deviates) {
            phase_suspect_++;
        } else {
            phase_suspect_ = 0;
            phase_ref_ips_ = ema_alpha_ * ips_ref_est + (1.0 - ema_alpha_) * phase_ref_ips_;
            phase_ref_stall_ = ema_alpha_ * stall_w + (1.0 - ema_alpha_) * phase_ref_stall_;
        }
        phase_change = phase_suspect_ >= phase_persist_ && intervals_since_probe_ >= phase_holdoff_;
    }
    have_prev_phase_sample_ = true;

    // --- Smoothed reference fractions, per active domain ---
    const bool reset_ema = first_sample || phase_change;
    for (int d = 0; d < domain_count_; ++d) {
        if (share[d] < min_domain_share_) continue;
        const double a = reset_ema ? 1.0 : ema_alpha_;
        ema_cf_[d] = a * dec[d].cf + (1.0 - a) * ema_cf_[d];
        ema_uf_[d] = a * dec[d].uf + (1.0 - a) * ema_uf_[d];
        ema_mf_[d] = a * dec[d].mf + (1.0 - a) * ema_mf_[d];
        ema_rho_[d] = a * dec[d].rho + (1.0 - a) * ema_rho_[d];
    }

    const Eval now = evaluate(current_core_index_, current_uncore_index_by_domain_, share, cap_khz);
    // Run-average power so far (package + DRAM); the measured interval power until there's history.
    const double p_avg = cum_time_s_ > 0.0 ? cum_energy_j_ / cum_time_s_ : now.p;

    const char* status = "NORMAL";
    bool run_model = true;
    double predicted_vs_probe = 0.0, realized_vs_probe = 0.0;

    if (first_sample) {
        // The first interval's counters run from thread registration, which
        // precedes the monitor timer, so its IPS is inflated (~27% on a
        // steady compute loop on persia). Treat startup like a phase change.
        startProbe();
        status = "STARTUP";
        run_model = false;
    } else if (probe_pending_) {
        // This interval ran at (P_0, chosen uncore) in the new phase.
        baseline_ips_ = ips;
        if (!ref_cyc_missing_ && g.ref > 0 && !cap_limited) f_limit_khz_ = f_eff;
        probe_pending_ = false;
        phase_ref_ips_ = ips_ref_est;
        phase_ref_stall_ = stall_w;
        phase_suspect_ = 0;
        status = "PROBED";
    } else if (phase_change) {
        phase_changes_++;
        baseline_ips_ = 0.0;
        startProbe();
        status = "PHASE";
        run_model = false;
    } else if (settled && have_prev_prediction_ && baseline_ips_ > 0.0 && ips > 0.0) {
        // Only judge settled intervals: right after a core P-state change,
        // part of the interval ran at the old frequency, so its IPS says
        // little about the new one (and reacting to it made the corrector
        // undo every step on persia).
        const Eval at_probe = evaluate(0, probe_uncore_index_, share, cap_khz);
        predicted_vs_probe = at_probe.t > 0.0 ? now.t / at_probe.t - 1.0 : 0.0;
        realized_vs_probe = baseline_ips_ / ips - 1.0;
        if (realized_vs_probe - predicted_vs_probe > beta_ * corrector_margin_) {
            // The model is too optimistic here: take the single step up
            // (core, or one socket's uncore) predicted to buy the most time.
            double best_t = now.t;
            int best = -2;  // -1 = core, d >= 0 = that domain's uncore
            if (current_core_index_ > 0) {
                const double t = evaluate(current_core_index_ - 1, current_uncore_index_by_domain_, share, cap_khz).t;
                if (t < best_t) { best_t = t; best = -1; }
            }
            if (uncore_controlled) {
                for (int d = 0; d < domain_count_; ++d) {
                    if (current_uncore_index_by_domain_[d] == 0) continue;
                    std::vector<size_t> ui = current_uncore_index_by_domain_;
                    ui[d]--;
                    const double t = evaluate(current_core_index_, ui, share, cap_khz).t;
                    if (t < best_t) { best_t = t; best = d; }
                }
            }
            // If the model sees no faster step, fall back to raising core.
            if (best == -2 && current_core_index_ > 0) best = -1;
            if (best == -1) setCore(current_core_index_ - 1);
            else if (best >= 0) setUncore(best, current_uncore_index_by_domain_[best] - 1);
            if (best != -2) {
                status = "CORRECTED";
                run_model = false;
            }
        }
    }

    double t_min = 0.0, t_chosen = now.t, p_chosen = now.p;
    if (run_model) {
        // Candidate uncore settings: every combination for up to two sockets,
        // one shared setting beyond that (the search is 16^D otherwise).
        std::vector<std::vector<size_t>> uncore_sets;
        const size_t nu = uncore_controlled ? uncore_pstates_khz_.size() : 1;
        if (!uncore_controlled) {
            uncore_sets.push_back(current_uncore_index_by_domain_);
        } else if (domain_count_ == 1) {
            for (size_t a = 0; a < nu; ++a) uncore_sets.push_back({a});
        } else if (domain_count_ == 2) {
            for (size_t a = 0; a < nu; ++a)
                for (size_t b = 0; b < nu; ++b) uncore_sets.push_back({a, b});
        } else {
            for (size_t a = 0; a < nu; ++a) uncore_sets.push_back(std::vector<size_t>(domain_count_, a));
        }

        std::vector<Eval> evals;
        evals.reserve(core_pstates_khz_.size() * uncore_sets.size());
        t_min = std::numeric_limits<double>::infinity();
        for (size_t ci = 0; ci < core_pstates_khz_.size(); ++ci) {
            for (const auto& us : uncore_sets) {
                evals.push_back(evaluate(ci, us, share, cap_khz));
                t_min = std::min(t_min, evals.back().t);
            }
        }
        double best_j = std::numeric_limits<double>::infinity();
        size_t best_ci = current_core_index_, best_us = 0;
        for (size_t ci = 0, k = 0; ci < core_pstates_khz_.size(); ++ci) {
            for (size_t s = 0; s < uncore_sets.size(); ++s, ++k) {
                const Eval& e = evals[k];
                if (e.t > (1.0 + beta_) * t_min) continue;
                const double j = objective_edp_ ? e.t * (e.p + p_avg) : e.t * e.p;
                // Prefer higher frequencies on (near-)ties: the loops run from
                // high to low, so only take a strictly better candidate.
                if (j < best_j * (1.0 - 1e-9)) { best_j = j; best_ci = ci; best_us = s; }
            }
        }
        // Each knob leaves its hardware default -- core at P_0, uncore
        // unrestricted (set 0: highest P-state, below which the firmware
        // still scales uncore on its own) -- only if that alone is predicted
        // to gain more than min_gain_. Small predicted gains were within the
        // model's error and turned into losses on persia; checking the
        // combination against the all-default point instead let a marginal
        // core step ride along with a large uncore gain (NPB ep: core 2.7
        // GHz, 3.4% slower for ~2% less power).
        auto objective = [&](size_t ci, size_t s) {
            const Eval& e = evals[ci * uncore_sets.size() + s];
            if (e.t > (1.0 + beta_) * t_min) return std::numeric_limits<double>::infinity();
            return objective_edp_ ? e.t * (e.p + p_avg) : e.t * e.p;
        };
        if (best_ci != 0) {
            size_t s0 = 0;  // best uncore set with core at P_0
            for (size_t s = 1; s < uncore_sets.size(); ++s) if (objective(0, s) < objective(0, s0)) s0 = s;
            if (best_j > (1.0 - min_gain_) * objective(0, s0)) { best_ci = 0; best_us = s0; best_j = objective(0, s0); }
        }
        if (best_us != 0 && best_j > (1.0 - min_gain_) * objective(best_ci, 0)) {
            best_us = 0;
        }
        const Eval& chosen = evals[best_ci * uncore_sets.size() + best_us];
        t_chosen = chosen.t; p_chosen = chosen.p;

        bool changed = false;
        if (best_ci != current_core_index_) { setCore(best_ci); changed = true; }
        for (int d = 0; d < domain_count_; ++d) {
            if (uncore_sets[best_us][d] != current_uncore_index_by_domain_[d]) {
                setUncore(d, uncore_sets[best_us][d]);
                changed = true;
            }
        }
        if (changed && std::strcmp(status, "NORMAL") == 0) status = "CHANGED";
    }
    have_prev_prediction_ = true;

    // Global smoothed fractions, cycle-weighted over active domains (logging).
    double gcf = 0.0, guf = 0.0, gmf = 0.0, w = 0.0;
    for (int d = 0; d < domain_count_; ++d) {
        if (share[d] < min_domain_share_) continue;
        gcf += ema_cf_[d] * share[d]; guf += ema_uf_[d] * share[d]; gmf += ema_mf_[d] * share[d]; w += share[d];
    }
    if (w > 0.0) { gcf /= w; guf /= w; gmf /= w; }
    double pkg_total = 0.0;
    for (double p : pkg_w) pkg_total += p;

    printf("[URJA][%s][SLBDVFS][AGGREGATED]> TOT_CYC: %lld, TOT_INS: %lld, REF_CYC: %lld, MEM_STALL: %lld, L2_STALL: %lld, "
           "IPC: %.4f, STALL_FRAC: %.4f, F_EFF: %.3f GHz, F_LIMIT: %.3f GHz, CF: %.4f, UF: %.4f, MF: %.4f, "
           "PKG_W: %.1f, P_AVG: %.1f, T_PRED: %.4f, T_MIN: %.4f, P_PRED: %.1f, "
           "REALIZED: %.4f, PREDICTED: %.4f, IPS_REF_EST: %.4e, BASE_IPS: %.4e, PHASES: %d, "
           "STATUS: %s, CORE: P_%zu/P_%zu (%.3f GHz), DOMAINS: %d, FALLBACK: %d\n",
           current_timestamp_.c_str(),
           g.cyc, g.ins, g.ref, g.mem_stall, g.l2_stall,
           ipc, stall_w, f_eff / 1e6, f_limit_khz_ / 1e6, gcf, guf, gmf,
           pkg_total, p_avg, t_chosen, t_min, p_chosen,
           realized_vs_probe, predicted_vs_probe, ips_ref_est, baseline_ips_, phase_changes_,
           status,
           current_core_index_, core_pstates_khz_.size() - 1,
           core_pstates_khz_[current_core_index_] / 1e6,
           domain_count_,
           use_fallback_ipc_model_ ? 1 : 0);

    for (int d = 0; d < domain_count_; ++d) {
        printf("[URJA][%s][SLBDVFS][UNCORE]> DOMAIN: %d, SHARE: %.3f, F_EFF: %.3f GHz, CF: %.4f, UF: %.4f, MF: %.4f, RHO: %.3f, "
               "PKG_W: %.1f, DRAM_W: %.1f, ACTIVITY: %.3f, F_CAP: %.3f GHz, UNCORE_FREQ: %.3f GHz\n",
               current_timestamp_.c_str(), d, share[d], dec[d].f_eff / 1e6,
               ema_cf_[d], ema_uf_[d], ema_mf_[d], ema_rho_[d],
               pkg_w[d], dram_w_[d], activity_[d],
               std::min(cap_khz[d][current_uncore_index_by_domain_[d]] / 1e6, 99.0),
               uncore_pstates_khz_[current_uncore_index_by_domain_[d]] / 1e6);
    }

    std::fill(sums_.begin(), sums_.end(), Counters{});
    std::fill(pkg_uj_.begin(), pkg_uj_.end(), 0);
    std::fill(dram_uj_.begin(), dram_uj_.end(), 0);
}
