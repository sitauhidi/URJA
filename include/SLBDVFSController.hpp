#ifndef SLB_DVFS_CONTROLLER_HPP
#define SLB_DVFS_CONTROLLER_HPP

#include "ILogger.hpp"
#include "PowerUtils.hpp"
#include <map>
#include <string>
#include <unordered_map>
#include <vector>
#include <cstdint>

// SLB-DVFS: Slowdown-Bounded DVFS, joint core + per-socket uncore, choosing
// the setting with the lowest predicted energy (or EDP) within a slowdown
// bound, and leaving the hardware default in place unless the predicted gain
// is worth it.
//
// Time model. Every interval, each uncore domain's (socket's) cycles are split into
//   compute -- scales with core frequency,
//   L3      -- cycles stalled beyond L2 but not on DRAM (L3 hits, mesh,
//              on-chip snoops): URJA_SLB_UNCORE_STALL_EVENT minus URJA_SLB_STALL_EVENT,
//   DRAM    -- cycles stalled on DRAM (URJA_SLB_STALL_EVENT),
// and projected to a fixed reference point (P_0, highest uncore P-state).
// Stall latencies are a part that scales with 1/f_uncore plus the rest
// (core-clocked for L3, fixed for DRAM); measured on persia with a pointer
// chase at 2.3 GHz uncore: L3 hit 24.6 ns (~70% uncore-scaled), local DRAM
// 100.5 ns (~30%). Those shares are URJA_SLB_L3_UNCORE_FRAC / _DRAM_UNCORE_FRAC.
// The DRAM term is split by the remote share of L3-miss loads (rho, from
// MEM_LOAD_L3_MISS_RETIRED): remote DRAM and other-node cache hits cross both
// sockets' meshes, so ~37% of their latency (URJA_SLB_REMOTE_UNCORE_FRAC)
// follows the mean of both sockets' 1/f_uncore. Lowering one socket's uncore
// therefore also slows the other socket's remote traffic.
//
// Delivered core frequency. Requests are not what the cores run at: under
// all-core load they are held at the all-core turbo limit (~2.8 GHz on
// persia, ~2.45 GHz with AVX) or lower by the package power limit. The
// controller measures delivered frequency (TOT_CYC / REF_CYC * base), learns
// each request's delivered/requested ratio, measures the turbo limit at
// (P_0, chosen uncore) probes, and predicts the power-limited frequency at
// any uncore setting from its power model -- so it sees that lowering uncore
// frees package power for the cores.
//
// Power model (per socket, calibrated offline with helper-urja/power_calib):
//   P_pkg(f, fu) = A(fu) + k * G(f),  A(fu) = a0 + a1*fu + a2*fu^2,  G(f) = b1*f + b3*f^3
// (GHz, W). The activity factor k is re-estimated every interval from the
// socket's measured RAPL package power; DRAM power is taken as measured.
//
// Decision. Every candidate (core P-state, uncore P-state per socket) gets a
// predicted time T (slowest active socket) and power P (all packages + DRAM).
// Among candidates with T <= (1 + beta) * T_min, it picks the one minimising
//   energy (default): T * P,
//   edp             : T * (P + P_avg)  -- the per-interval rule that minimises
//                     total EDP, P_avg being the run's average power so far,
// unless it beats the hardware default (P_0, uncore unrestricted, which the
// firmware still scales on its own) by less than URJA_SLB_MIN_GAIN.
//
// Safety net. A corrector compares realized IPS with a baseline measured at a
// (P_0, chosen uncore) probe; if realized slowdown exceeds the model's
// prediction for the current setting by more than beta * CORRECTOR_MARGIN,
// it takes the single step (core or one socket's uncore up) predicted to buy
// the most time back. Probes run at startup and on detected phase changes
// (a deviation from the phase's running reference that persists, at least
// URJA_SLB_PHASE_HOLDOFF intervals after the previous probe).
class SLBDVFSController : public ILogger {
public:
    SLBDVFSController();

    void logLine(const char* timestamp, const LogTag tag, const std::string& message) override;

    void logParams(const char* timestamp, const LogTag tag,
        const std::vector<std::pair<std::string, long long>>& kvPairs) override;

    void logParams(const char* timestamp, const LogTag tag,
        pid_t tid, pthread_t pthreadId,
        const std::vector<std::pair<std::string, long long>>& kvPairs) override;

    void logParams(const char* timestamp, const LogTag tag1, const LogTag tag2,
        pid_t tid, pthread_t pthreadId,
        const std::vector<std::pair<std::string, long long>>& kvPairs) override {}

    void process() override;

private:
    // Per-domain counter sums for one interval.
    struct Counters {
        long long cyc = 0, ins = 0, ref = 0, mem_stall = 0, l2_stall = 0, miss_loads = 0, remote_loads = 0;
    };

    // Per-domain time decomposition, as fractions of time at the reference
    // point (cf + uf + mf == 1), plus what's needed to project IPS.
    struct Decomposition {
        double cf = 1.0, uf = 0.0, mf = 0.0;
        double rho = 0.0;     // remote share of the DRAM-level loads (other NUMA node's memory or cache)
        double t_cur = 0.0;   // thread-seconds this interval at the current operating point
        double t_ref = 0.0;   // the same work at the reference point
        double f_eff = 0.0;   // measured core frequency, kHz
        double stall_frac = 0.0;  // (L3 + DRAM) stall fraction as measured
    };

    // A candidate operating point's prediction.
    struct Eval {
        double t = 0.0;   // time relative to the reference point (slowest active socket)
        double p = 0.0;   // package + DRAM power, all sockets, W
    };

    // P-state ladders, index 0 = highest frequency ... last index = lowest.
    std::vector<uint64_t> core_pstates_khz_;
    std::vector<uint64_t> uncore_pstates_khz_;

    // Counter names.
    std::string stall_event_;         // URJA_SLB_STALL_EVENT: DRAM-stall cycles (default MEMORY_ACTIVITY.STALLS_L3_MISS)
    std::string uncore_stall_event_;  // URJA_SLB_UNCORE_STALL_EVENT: beyond-L2 stall cycles (default MEMORY_ACTIVITY.STALLS_L2_MISS)
    std::string ref_cyc_event_;       // URJA_SLB_REF_CYC_EVENT: reference cycles at base frequency
    std::string miss_loads_event_;    // URJA_SLB_MISS_LOADS_EVENT: retired loads that missed L3 (any source)
    std::string remote_loads_event_;  // URJA_SLB_REMOTE_LOADS_EVENT: the subset served by another NUMA node

    // Tunables.
    double beta_;                  // URJA_SLB_BETA: max predicted slowdown vs. the fastest setting, default 0.05
    bool objective_edp_;           // URJA_SLB_OBJECTIVE: "energy" (default) or "edp"
    double min_gain_;              // URJA_SLB_MIN_GAIN: predicted gain over the hardware default needed to act, default 0.02
    bool dry_run_;                 // URJA_SLB_DRY_RUN: decide and log, but never write frequencies
    double ema_alpha_;             // URJA_SLB_EMA_ALPHA: smoothing for the cf/uf/mf and activity EMAs, default 0.3
    double ipc_max_ref_;           // URJA_SLB_IPC_MAX_REF: fallback-mode reference IPC, default 4.0
    double corrector_margin_;      // URJA_SLB_CORRECTOR_MARGIN: corrector trips at predicted + beta*margin, default 0.5
    int warmup_intervals_;         // URJA_SLB_WARMUP_INTERVALS: intervals before missing-counter detection, default 3
    double phase_ips_threshold_;   // URJA_SLB_PHASE_IPS_THRESHOLD: relative jump in reference-projected IPS marking a phase change, default 0.3
    double phase_stall_threshold_; // URJA_SLB_PHASE_STALL_THRESHOLD: absolute jump in stall fraction marking a phase change, default 0.15
    int phase_persist_;            // URJA_SLB_PHASE_PERSIST: consecutive deviating intervals needed, default 2
    int phase_holdoff_;            // URJA_SLB_PHASE_HOLDOFF: min intervals between probes, default 10
    double min_domain_share_;      // URJA_SLB_MIN_DOMAIN_SHARE: cycle share below which a socket counts as idle, default 0.05
    double base_khz_;              // URJA_SLB_BASE_KHZ: rate of the reference-cycles counter (default: cpufreq base_frequency)
    double kappa_l3_;              // URJA_SLB_L3_UNCORE_FRAC: share of L3-hit latency that scales with 1/f_uncore, default 0.7
    double kappa_dram_;            // URJA_SLB_DRAM_UNCORE_FRAC: share of local DRAM latency that scales with 1/f_uncore, default 0.3
    double kappa_remote_;          // URJA_SLB_REMOTE_UNCORE_FRAC: share of remote latency that scales with both sockets' 1/f_uncore, default 0.37
    double pa_[3];                 // URJA_SLB_PWR_UNCORE: A(fu) coefficients a0,a1,a2
    double pb_[2];                 // URJA_SLB_PWR_CORE: G(f) coefficients b1,b3

    double interval_s_;            // derived from URJA_INTERVAL_MS

    int domain_count_ = 1;
    std::vector<Counters> sums_;   // per domain, reset every interval

    // Energy, per domain, reset every interval (uJ), and the RAPL zone -> domain map.
    std::map<int, int> zone_to_domain_;
    std::vector<long long> pkg_uj_, dram_uj_;
    std::vector<double> cap_w_;    // package power limit per domain (RAPL constraint_0, or URJA_SLB_PKG_CAP_W)
    bool saw_energy_ = false;
    double cum_energy_j_ = 0.0, cum_time_s_ = 0.0;

    // Counter availability, detected empirically: ThreadInfo reports only
    // events that were actually added to its eventset, so a name showing up
    // in kvPairs at all means it is really being counted.
    bool saw_stall_event_ = false;
    bool saw_uncore_stall_event_ = false;
    bool saw_ref_cyc_ = false;
    int intervals_seen_ = 0;
    bool use_fallback_ipc_model_ = false;
    bool uncore_signal_missing_ = false;
    bool ref_cyc_missing_ = false;

    // Core state.
    size_t current_core_index_ = 0;
    bool core_changed_ = false;            // setCore changed the P-state since the last process()
    std::vector<double> delivered_ratio_;  // per core P-state: EMA of delivered / requested frequency
    double f_limit_khz_ = 0.0;             // all-core turbo/AVX limit measured at probes; 0 = unknown
    double baseline_ips_ = 0.0;            // IPS measured at the probe point
    bool have_prev_prediction_ = false;

    // Per-domain state.
    bool uncore_actuation_enabled_ = false;
    std::vector<size_t> current_uncore_index_by_domain_;
    std::vector<size_t> probe_uncore_index_;
    std::vector<double> ema_cf_, ema_uf_, ema_mf_, ema_rho_;
    std::vector<double> activity_;         // power-model activity factor k
    std::vector<double> dram_w_;           // measured DRAM power, EMA

    // Phase-change detection / probing.
    // Each interval is compared with a running reference for the current
    // phase (not just the previous interval), so a change has to persist
    // before it counts, and probes are spaced at least phase_holdoff_ apart.
    bool have_prev_phase_sample_ = false;
    double phase_ref_ips_ = 0.0;
    double phase_ref_stall_ = 0.0;
    int phase_suspect_ = 0;
    int intervals_since_probe_ = 0;
    bool probe_pending_ = false;
    int phase_changes_ = 0;

    std::string current_timestamp_;

    // Thread -> socket, resolved once per thread from its CPU affinity mask.
    // Threads whose mask spans several sockets (not pinned) are attributed
    // once, to the socket they were on when first seen, and counted.
    std::unordered_map<pid_t, int> tid_domain_;
    int unconfined_threads_ = 0;
    int unconfined_reported_ = 0;

    PowerUtils::CpuManager& power_;

    int resolveDomainForTid(pid_t tid);
    void initRapl();
    Decomposition decompose(const Counters& c, double f_requested_khz, double fu_cur_khz, double fu_other_khz) const;
    // Mean uncore frequency (kHz) of the sockets other than d, for setting ui.
    double otherUncoreKhz(int d, const std::vector<size_t>& ui) const;
    // Time at (f, fu) relative to the reference point, from reference
    // fractions; fu_other is the uncore frequency of the socket(s) serving
    // this socket's remote accesses.
    double timeRatio(double cf, double uf, double mf, double rho, double f, double fu, double fu_other) const;
    // Inverse of the DRAM term's latency scaling at (fu, fu_other).
    double dramScale(double rho, double fu, double fu_other) const;
    double uncorePowerW(double fu_ghz) const;
    double corePowerW(double f_ghz) const;
    // Highest core frequency (GHz) socket d can hold under its power limit at uncore fu.
    double capGHz(int d, double fu_ghz) const;
    // Core frequency (kHz) socket d is expected to deliver for request ci at uncore ui.
    double deliveredKhz(int d, size_t ci, size_t ui, const std::vector<std::vector<double>>& cap_khz) const;
    Eval evaluate(size_t ci, const std::vector<size_t>& ui, const std::vector<double>& share,
                  const std::vector<std::vector<double>>& cap_khz) const;
    void setCore(size_t index);
    void setUncore(int domain, size_t index);
    void startProbe();
};

#endif
