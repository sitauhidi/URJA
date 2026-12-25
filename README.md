# URJA: Unified Runtime Job Analyzer

**URJA** is a lightweight dynamic monitoring library designed to log per-thread hardware performance counters (via PAPI) and energy consumption (via RAPL) for multithreaded applications with no code changes to the target program.

It also provides simple, built-in dynamic frequency scaling policies based on runtime metrics (e.g., L3 cache miss ratio).

## Requirements

- Linux
- papi (6.0+)
- C++17

### Assumptions

- You have installed PAPI and exported `PAPI_DIR` pointing to its installation location,
- The target program uses `pthread_create` for thread spawning,
- For shell energy backend - file `/path/to/rapl_read.sh` is available and accessible (see below).

## Installation

Install PAPI and point to it

```bash
export PAPI_DIR=/path/to/papi/
```

Build the shared library

```bash
make
```

### Running

There are two primary ways to run your application with **URJA**.

#### Method 1: Using the urja Wrapper (Recommended)

`scripts/urja` sets `LD_PRELOAD` and the mode-specific environment variables for you, then launches your application directly. It locates `liburja.so` relative to its own path, so it works regardless of where the repo is cloned.

```bash
scripts/urja [mode] [--] /path/to/your_app [app args...]
```

`mode` is one of `stdio`, `file`, `csv` (default for this wrapper), `naive`, `trident`, `fsllcm` — see [Configuration](#configuration-environment-variables) below for what each mode does and its settings. For example:

```bash
scripts/urja trident /path/to/your_app
```

In `csv` mode, `URJA_CSV_PAPI_FILE`/`URJA_CSV_ENERGY_FILE` default to auto-generated names in the current directory (tagged with the command name, a timestamp, and the PID) rather than a fixed path — since this wrapper is meant to be callable from anywhere via `$PATH`, there's no single sane fixed default, and repeated or concurrent runs must not overwrite each other.

Each mode's settings (thresholds, frequencies, file paths, ...) fall back to sane defaults but can be overridden by exporting the corresponding environment variable before calling `urja` — this also lets you set a mode once and reuse it across multiple runs without repeating it as an argument:

```bash
export URJA_LOGGER=naive
export URJA_NAIVE_MAX_FREQ=3200000
scripts/urja /path/to/your_app
```

> Add `scripts/` to your `PATH` (e.g. `export PATH="$HOME/urja/scripts:$PATH"`) to invoke it as plain `urja` from anywhere.

#### Method 2: Manual LD_PRELOAD

You can also manually preload the library.

Set your desired configuration options (see below).

Run your application, specifying `LD_PRELOAD` directly:

```bash
LD_PRELOAD=build/bin/liburja.so /path/to/your_app
```

## Configuration (Environment Variables)

**URJA** is configured entirely through environment variables.

### General Settings

#### URJA_PAPI_EVENTS
- Description: Comma-separated list of PAPI events to monitor.
- Example: `export URJA_PAPI_EVENTS=PAPI_TOT_CYC,PAPI_TOT_INS,PAPI_L3_TCM`

#### URJA_INTERVAL_MS
- Description: The monitoring and logging interval in milliseconds.
- Example: `export URJA_INTERVAL_MS=200`

#### URJA_ENERGY_BACKEND
- Description: Selects the backend for reading energy consumption.
- Options:
    - `sysfs`: (Recommended) Reads from `/sys/class/powercap/intel-rapl`.
    - `shell`: Uses the deprecated `rapl_read.sh` script (requires root).
- Example: `export URJA_ENERGY_BACKEND=sysfs`

### Logger & Policy Selection

#### URJA_LOGGER
- Description: Selects the output logger or dynamic scaling policy. If unset, the library itself defaults to `stdio` (relevant for Method 2 below); the `scripts/urja` wrapper defaults to `csv` instead.
- Options:
    - `stdio`: Prints monitoring data to stdout.
    - `file`: Writes monitoring data to a specified log file.
    - `csv`: Writes PAPI counters and energy readings to two separate CSV files.
    - `naive`: Enables a simple dynamic frequency scaling policy.
    - `trident`: Enables a 3-level dynamic frequency scaling policy.
    - `fsllcm`: Enables the FS-LLCM N-level dynamic frequency scaling policy, linearly mapped from LLC misses per kilo-instruction.
    - `slbdvfs`: Enables SLB-DVFS, a slowdown-bounded, prefetch-robust, joint core+uncore policy.
- Example: `export URJA_LOGGER=naive`

### Logger-Specific Settings

#### LOGGER: **file**
##### `URJA_LOG_FILE`
- Description: The full path for the output log file when using `URJA_LOGGER=file`.
- Example: `export URJA_LOG_FILE=/tmp/urja.log`

#### LOGGER: **csv**
##### `URJA_CSV_PAPI_FILE`
- Description: Full path for the CSV file holding per-thread PAPI counter deltas (columns: `timestamp,tag,tid,pthread_id,counter,value`).
- Example: `export URJA_CSV_PAPI_FILE=/tmp/urja_papi.csv`

##### `URJA_CSV_ENERGY_FILE`
- Description: Full path for the CSV file holding energy readings (columns: `timestamp,tag,domain,value`).
- Example: `export URJA_CSV_ENERGY_FILE=/tmp/urja_energy.csv`

> Both files are truncated (not appended) at startup, and are flushed once per monitoring interval so a killed job still leaves usable data. Free-text INIT/ERROR/DEBUG messages are printed to stderr rather than written into either CSV.

#### LOGGER: **naive** (Naive Policy)
This policy adjusts CPU frequency between two levels (min/max) based on a single threshold.

##### `URJA_NAIVE_THRESHOLD`
- Description: The performance counter ratio (e.g., L3 miss ratio) threshold to trigger frequency changes.
- Example: `export URJA_NAIVE_THRESHOLD=0.005`

##### `URJA_NAIVE_MIN_FREQ`
- Description: The minimum frequency (in kHz) for the policy.
- Example: `export URJA_NAIVE_MIN_FREQ=800000`

##### `URJA_NAIVE_MAX_FREQ`
- Description: The maximum frequency (in kHz) for the policy.
- Example: `export URJA_NAIVE_MAX_FREQ=2800000`

#### LOGGER: **trident** (Trident Policy)
This policy adjusts CPU frequency between three levels (min/mid/max) based on two
thresholds on `ratio = L3_TCM / TOT_INS` (LLC misses per instruction, i.e.
MPKI / 1000), aggregated over all threads each interval:

| Condition | Interpretation | Frequency |
|---|---|---|
| `ratio < LOWER_THRESHOLD - HYSTERESIS` | compute-bound | `MAX_FREQ` |
| `LOWER_THRESHOLD + HYSTERESIS <= ratio <= UPPER_THRESHOLD - HYSTERESIS` | balanced | `MID_FREQ` |
| `ratio > UPPER_THRESHOLD + HYSTERESIS` | memory-bound | `MIN_FREQ` |
| otherwise (inside a hysteresis band) | ambiguous | unchanged |

The controller keeps a sliding window of the last `WINDOW_SIZE` ratios. When it
sees more than `TRANSITION_LIMIT` interval-to-interval jumps larger than
`NOISE_FLOOR` inside that window (a phase-changing / noisy workload) it decides on
the windowed mean instead of the instantaneous ratio, to suppress frequency
oscillation; otherwise it uses the instantaneous ratio for responsiveness.

The defaults below were calibrated from an NPB3.4.3 D-class sweep. Note
`HYSTERESIS` must be smaller than `LOWER_THRESHOLD`, otherwise
`LOWER_THRESHOLD - HYSTERESIS` is negative and the `MAX_FREQ` branch can never be
taken.

##### `URJA_TRIDENT_LOWER_THRESHOLD`
- Description: Below this ratio (minus `HYSTERESIS`) the workload is treated as compute-bound and frequency is set to `MAX_FREQ`.
- Default: `0.003` (3 MPKI)
- Example: `export URJA_TRIDENT_LOWER_THRESHOLD=0.003`

##### `URJA_TRIDENT_UPPER_THRESHOLD`
- Description: Above this ratio (plus `HYSTERESIS`) the workload is treated as memory-bound and frequency is set to `MIN_FREQ`. Between the two thresholds, `MID_FREQ` is used.
- Default: `0.045` (45 MPKI)
- Example: `export URJA_TRIDENT_UPPER_THRESHOLD=0.045`

##### `URJA_TRIDENT_HYSTERESIS`
- Description: Half-width of the dead band around each threshold; a decision only changes once the ratio moves this far past a threshold. Must be `< URJA_TRIDENT_LOWER_THRESHOLD`.
- Default: `0.001` (1 MPKI)
- Example: `export URJA_TRIDENT_HYSTERESIS=0.001`

##### `URJA_TRIDENT_WINDOW_SIZE`
- Description: Number of past intervals kept for the moving average / transition count. Its time span is `WINDOW_SIZE * URJA_INTERVAL_MS`. Smaller values track phase changes faster; larger values smooth more.
- Default: `6`
- Example: `export URJA_TRIDENT_WINDOW_SIZE=6`

##### `URJA_TRIDENT_NOISE_FLOOR`
- Description: Minimum interval-to-interval change in `ratio` that counts as a "transition" for the window-average collapse.
- Default: `0.01` (10 MPKI)
- Example: `export URJA_TRIDENT_NOISE_FLOOR=0.01`

##### `URJA_TRIDENT_TRANSITION_LIMIT`
- Description: If the number of transitions in the window exceeds this, the controller switches from the instantaneous ratio to the windowed mean.
- Default: `2`
- Example: `export URJA_TRIDENT_TRANSITION_LIMIT=2`

##### `URJA_TRIDENT_MIN_FREQ`
- Description: The minimum frequency (in kHz).
- Example: `export URJA_TRIDENT_MIN_FREQ=800000`

##### `URJA_TRIDENT_MID_FREQ`
- Description: The middle frequency (in kHz).
- Example: `export URJA_TRIDENT_MID_FREQ=1400000`

##### `URJA_TRIDENT_MAX_FREQ`
- Description: The maximum frequency (in kHz).
- Example: `export URJA_TRIDENT_MAX_FREQ=2000000`

#### LOGGER: **fsllcm** (FS-LLCM Policy)
Frequency Scaling via LLC Misses, from Hebbar, R. and Milenkovic, A., 2022. *PMU-events-driven DVFS techniques for improving energy efficiency of modern processors.* ACM TOMPECS, 7(1), pp.1-31.

This policy computes LLC misses per kilo-instruction (MPKI) each interval and linearly maps it onto a caller-supplied list of P-states: `P_0` (index 0, highest frequency) through `P_n` (last index, lowest frequency). A low MPKI (compute-bound) selects a state near `P_0`; a high MPKI (memory-bound) selects a state near `P_n`. MPKI is bounded to `URJA_FSLLCM_MAX` before mapping, so anything at or above that value pins the lowest state.

##### `URJA_FSLLCM_PSTATES`
- Description: Comma-separated list of frequencies (in kHz), ordered from `P_0` (highest) to `P_n` (lowest). At least two states are required.
- Example: `export URJA_FSLLCM_PSTATES=3900000,3400000,2900000,2400000,1900000,1400000,900000`

##### `URJA_FSLLCM_MAX`
- Description: The MPKI value that maps to the lowest P-state (`P_n`); anything higher is clamped to it.
- Default: `100`
- Example: `export URJA_FSLLCM_MAX=100`

> The observation interval is `URJA_INTERVAL_MS`, shared with the other loggers — there is no separate interval setting for this policy.

#### LOGGER: **slbdvfs** (SLB-DVFS Policy)

**SLB-DVFS** (Slowdown-Bounded DVFS) jointly sets core frequency (one whole-node decision) and uncore frequency (one decision per socket). Every interval it predicts the time and power of every candidate setting from a counter-driven time model and a calibrated power model, and picks the one with the lowest predicted energy (or EDP) whose slowdown against the fastest candidate stays within `URJA_SLB_BETA` — unless that beats the hardware default by less than `URJA_SLB_MIN_GAIN`. See `DVFS/literature.md` for the design rationale.

**Time model.** Each socket's cycles are split into three parts, projected to a fixed reference point (`P_0`, highest uncore P-state):

| Part | Counter | Latency model |
|---|---|---|
| compute (`cf`) | the rest of the cycles | 1 / core frequency |
| L3 (`uf`): L3 hits, mesh, on-chip snoops | `URJA_SLB_UNCORE_STALL_EVENT` − `URJA_SLB_STALL_EVENT` | `kL3` share scales with 1 / uncore frequency, the rest with 1 / core frequency |
| DRAM (`mf`): local DRAM, plus remote DRAM and other-node cache hits | `URJA_SLB_STALL_EVENT` | local share (`1−ρ`): `kD` scales with this socket's 1 / uncore frequency, the rest is fixed; remote share (`ρ`): `kR` scales with the mean of both sockets' 1 / uncore frequency, the rest is fixed |

`kL3`, `kD` and `kR` (`URJA_SLB_L3_UNCORE_FRAC`, `URJA_SLB_DRAM_UNCORE_FRAC`, `URJA_SLB_REMOTE_UNCORE_FRAC`) were measured on persia with a pointer chase at pinned uncore frequencies (`helper-urja/uncore_latency_test.c`): at 2.3 GHz uncore an L3 hit takes 24.6 ns of which ~70% scales with uncore frequency, a local DRAM access 100.5 ns of which ~30% does, and a remote-socket DRAM access 151.4 ns of which ~37% does. `ρ` is the remote share of retired L3-miss loads (`URJA_SLB_REMOTE_LOADS_EVENT / URJA_SLB_MISS_LOADS_EVENT`); a hit in the other socket's cache costs about as much as local DRAM (427 vs 389 cycles at 4 GHz) and is counted as a DRAM-level stall, and it, like remote DRAM, crosses both sockets' meshes — so lowering one socket's uncore also slows the other socket's remote traffic. With sub-NUMA clustering (4 NUMA nodes on persia), "remote" also includes the same socket's other node, which makes this coupling conservative. A setting's time relative to the reference is `cf·(f_ref/f) + uf·((1−kL3)·f_ref/f + kL3·fu_ref/fu) + mf·[(1−ρ)·((1−kD) + kD·fu_ref/fu) + ρ·((1−kR) + kR·fu_ref·½(1/fu + 1/fu_other))]`, using the core frequency `f` the setting will actually *deliver*; the node's time is that of its slowest active socket. A socket with less than `URJA_SLB_MIN_DOMAIN_SHARE` of the cycles counts as idle for timing.

**Delivered core frequency.** Requests are not what the cores run at. Measured on persia at 128 threads: requests up to 2.4 GHz are delivered exactly, anything from 2.8 GHz up is held at the all-core turbo limit of 2.79 GHz (about 2.43 GHz for AVX code), and the 205 W package power limit can lower it further. The controller measures delivered frequency every interval as `TOT_CYC / REF_CYC · base frequency`, learns each request's delivered/requested ratio, measures the all-core turbo limit during probes, and predicts the power-limited frequency at any uncore setting from its power model — so it sees that lowering uncore frequency frees package power for the cores.

**Power model.** Per socket, `P_pkg(f, fu) = A(fu) + k·G(f)` with `A(fu) = a0 + a1·fu + a2·fu²` and `G(f) = b1·f + b3·f³` (GHz, W), fitted offline by `helper-urja/power_calib` (calibration loads `cpu`, `fma`, `mem`, `bw` and idle over a core × uncore grid at 128 threads; RMSE 6 W). The activity factor `k` is re-estimated every settled interval from the socket's measured RAPL package power, so it tracks how hard the running code drives the cores; DRAM power is taken as measured. The single factor under-predicts the uncore power of streaming code by about 25% (a per-workload uncore term fits to 2.3 W RMSE but needs a traffic signal online).

**Decision.** For every candidate (core P-state × uncore P-state per socket; all combinations for up to two sockets) it predicts time `T` and power `P` (all packages + DRAM). Among candidates with `T ≤ (1 + BETA)·T_min` it picks the minimum of
- `energy` (default): `T·P`.
- `edp`: `T·(P + P_avg)`, where `P_avg` is the run's average power so far. Minimising this each interval is what minimises the run's total EDP (`d(E·T) = T·dE + E·dT`); minimising each interval's own `E·T` would not.

If the winner beats the hardware default — `P_0` with uncore unrestricted (its highest P-state, below which the firmware still scales uncore on its own) — by less than `URJA_SLB_MIN_GAIN`, the default is kept. Firmware uncore scaling already picks close to what the model would for many codes (measured on NPB: 0.8 GHz for `ep`, 2.2–2.3 GHz for `mg` and `is`, 1.9 GHz for `cg`), so small predicted gains were within the model's error and turned into small losses.

**Why EDP leaves little room on persia.** EDP = energy × time = power × time², so lowering core frequency improves EDP only if package power falls more than twice as fast (proportionally) as time rises. The calibration shows package power falling only 0.6–0.8 times as fast as core frequency near the top (static and uncore power are a large share), while NPB kernels' time rises ~0.36 times as fast, so only strongly latency-bound code gains. Energy alone gains whenever power falls faster than time rises.

**Corrector and phases.** Probes run at startup and on each detected phase change: one interval at `P_0` with each socket's uncore left where it is (`STATUS: STARTUP`/`PHASE` → `PROBED`), measuring the corrector's baseline IPS and the all-core turbo limit. Probing at max uncore instead would measure a lower core frequency than the chosen uncore setting allows. On settled intervals, if the realized slowdown against that baseline exceeds the model's predicted slowdown for the current setting by more than `BETA · CORRECTOR_MARGIN`, the controller takes the single step up (core, or one socket's uncore) the model predicts buys the most time back (`STATUS: CORRECTED`). Each interval is compared with a running reference of the current phase: a phase change is a deviation of the stall fraction beyond `URJA_SLB_PHASE_STALL_THRESHOLD`, or of reference-projected IPS beyond a factor of `1 + URJA_SLB_PHASE_IPS_THRESHOLD`, that persists for `URJA_SLB_PHASE_PERSIST` intervals, at least `URJA_SLB_PHASE_HOLDOFF` intervals after the previous probe. (Comparing each interval only with the previous one fired 133 times in ~460 intervals on NPB `mg.D`.)

**Counters and energy.** `URJA_PAPI_EVENTS` must include `PAPI_TOT_CYC`, `PAPI_TOT_INS`, the reference-cycles event, both stall events and both load events — 3 fixed plus 4 programmable counters, which is all a hyperthread has on Sapphire Rapids. The `slbdvfs` mode in `scripts/urja` builds this list automatically unless you've exported `URJA_PAPI_EVENTS` yourself. Package and DRAM energy come from URJA's RAPL monitor (`URJA_ENERGY_BACKEND=sysfs`); zones are mapped to sockets through `/sys/class/powercap/intel-rapl:N/name`. Events that can't be counted are logged once and left out (see `ThreadInfo`); after `URJA_SLB_WARMUP_INTERVALS` intervals the controller degrades gracefully, logging a `[WARN]` line for each case: without the DRAM-stall event it falls back to an IPC-deficit model with uncore held at max, without the beyond-L2 event it holds uncore at max, without reference cycles it assumes requested frequencies are delivered, and without RAPL energy the power model runs with `k = 1`.

##### `URJA_SLB_STALL_EVENT` / `URJA_SLB_UNCORE_STALL_EVENT` / `URJA_SLB_REF_CYC_EVENT`
- Description: PAPI names of the DRAM-stall, beyond-L2-stall and reference-cycles counters. The stall defaults are raw Sapphire Rapids encodings, because the installed PAPI has no named SPR core events and `PAPI_RES_STL` doesn't exist there: `MEMORY_ACTIVITY.STALLS_L3_MISS` (event `0x47`, umask `0x09`, cmask `9`) and `MEMORY_ACTIVITY.STALLS_L2_MISS` (event `0x47`, umask `0x05`, cmask `5`). Other microarchitectures need their own encodings.
- Defaults: `perf_raw::r09000947` / `perf_raw::r05000547` / `ix86arch::UNHALTED_REFERENCE_CYCLES`

##### `URJA_SLB_MISS_LOADS_EVENT` / `URJA_SLB_REMOTE_LOADS_EVENT`
- Description: Retired loads that missed L3, and the subset served by another NUMA node (remote DRAM or another node's cache). Defaults are `MEM_LOAD_L3_MISS_RETIRED` (event `0xD3`) with umasks OR'ed: `0x0f` = local DRAM + remote DRAM + remote HITM + remote FWD, `0x0e` = the remote ones (verified on persia with `helper-urja/numa_counter_test.c`).
- Defaults: `perf_raw::r0fd3` / `perf_raw::r0ed3`

##### `URJA_SLB_CORE_PSTATES`
- Description: Comma-separated list of core frequencies (in kHz), strictly descending from `P_0` (highest) to `P_n` (lowest). At least two states are required. It can include turbo frequencies; the controller learns what each one delivers. No default — hardware-specific.
- Example: `export URJA_SLB_CORE_PSTATES=4000000,3900000,...,800000`

##### `URJA_SLB_UNCORE_PSTATES`
- Description: Comma-separated list of uncore frequencies (in kHz), strictly descending from highest to lowest. A single value disables uncore actuation (core-only mode). No default — hardware-specific.
- Example: `export URJA_SLB_UNCORE_PSTATES=2300000,2200000,...,800000`

##### `URJA_SLB_BETA`
- Description: Maximum predicted slowdown, relative to the fastest candidate setting, that the controller may trade for energy or EDP.
- Default: `0.05` (5%)

##### `URJA_SLB_OBJECTIVE`
- Description: What to minimise within the slowdown bound — `energy` (`T·P`) or `edp` (`T·(P + P_avg)`).
- Default: `energy`

##### `URJA_SLB_MIN_GAIN`
- Description: Predicted improvement over the hardware default (`P_0`, uncore unrestricted) required before the controller departs from it.
- Default: `0.02` (2%)

##### `URJA_SLB_DRY_RUN`
- Description: `1` runs all monitoring and decisions and logs them, but never writes a frequency — for measuring the controller's own overhead against an unmanaged run.
- Default: `0`

##### `URJA_SLB_PWR_UNCORE` / `URJA_SLB_PWR_CORE`
- Description: Power model coefficients `a0,a1,a2` for `A(fu)` and `b1,b3` for `G(f)`. Re-fit on other machines with `helper-urja/power_calib/calib.sbatch` and `fit_power.py`.
- Defaults (persia, in `scripts/urja`): `67.962,-8.001,10.292` / `22.5470,0.75792`

##### `URJA_SLB_PKG_CAP_W`
- Description: Package power limit per socket, in watts, used to predict power-limited core frequency.
- Default: each package's RAPL `constraint_0_power_limit_uw` (205 W on persia)

##### `URJA_SLB_L3_UNCORE_FRAC` / `URJA_SLB_DRAM_UNCORE_FRAC` / `URJA_SLB_REMOTE_UNCORE_FRAC`
- Description: Shares of L3-hit, local-DRAM and remote latency that scale with 1 / uncore frequency, at the highest uncore P-state. Re-measure on other machines with `helper-urja/uncore_latency_test.c`.
- Defaults: `0.7` / `0.3` / `0.37` (persia)

##### `URJA_SLB_BASE_KHZ`
- Description: Rate of the reference-cycles counter (the processor's base frequency), in kHz.
- Default: read from `/sys/devices/system/cpu/cpu0/cpufreq/base_frequency` (2000000 on persia)

##### `URJA_SLB_MIN_DOMAIN_SHARE`
- Description: Share of all cycles below which a socket is treated as idle (ignored by the time prediction; its power still counts).
- Default: `0.05`

##### `URJA_SLB_EMA_ALPHA`
- Description: Smoothing factor for each socket's moving averages of `cf`, `uf`, `mf`, `ρ`, the phase reference and the power-model activity factor (higher = more responsive). The time fractions reset on startup and on phase changes.
- Default: `0.3`

##### `URJA_SLB_IPC_MAX_REF`
- Description: Reference peak IPC used only by the fallback IPC-deficit model (when the DRAM-stall event is unavailable).
- Default: `4.0`

##### `URJA_SLB_CORRECTOR_MARGIN`
- Description: The corrector trips once realized slowdown exceeds the predicted slowdown by more than `BETA * CORRECTOR_MARGIN`.
- Default: `0.5`

##### `URJA_SLB_WARMUP_INTERVALS`
- Description: Number of intervals to wait before concluding that a counter or the energy feed is unavailable.
- Default: `3`

##### `URJA_SLB_PHASE_IPS_THRESHOLD` / `URJA_SLB_PHASE_STALL_THRESHOLD`
- Description: How far an interval must deviate from the current phase's running reference to count toward a phase change. Each detected change costs one probe interval at `P_0` (see `PHASES:` in the log).
- Defaults: `0.3` / `0.15`

##### `URJA_SLB_PHASE_PERSIST` / `URJA_SLB_PHASE_HOLDOFF`
- Description: Consecutive deviating intervals needed for a phase change, and the minimum number of intervals between probes.
- Defaults: `2` / `10`

> The observation interval is `URJA_INTERVAL_MS`, shared with the other loggers. As with every other URJA policy, `CpuManager::setGovernor()` is a no-op stub — URJA only ever writes `scaling_max_freq`/uncore `max_freq_khz`, it never touches the cpufreq governor itself. Pin the `performance` governor with the full hardware frequency range yourself before running `slbdvfs` (e.g. `cpupower frequency-set -g performance -d <min> -u <max>`), or its frequency writes won't be honored as a hard ceiling under `powersave`/`ondemand`.

## Set perf_event_paranoid

To allow URJA (via PAPI) to access hardware counters, make sure:

```bash
cat /proc/sys/kernel/perf_event_paranoid
```

Returns 2 or less (e.g., 2, 1, 0, or -1).

Use the following command to lower it temporarily:

```bash
sudo sh -c 'echo 2 > /proc/sys/kernel/perf_event_paranoid'
```

### Requirements for `URJA_ENERGY_BACKEND=shell`

> ⚠️ This is not recommended and will be depricated in the future.

You only need to run URJA with root access if you choose the shell energy backend (e.g., `/path/to/rapl_read.sh`).

In that case, the script must be executable and present in the sudoers list without password prompt to allow non-interactive execution.

For example, add this line to your `/etc/sudoers` file using `visudo`:

```bash
your_username ALL=(ALL) NOPASSWD: /path/to/rapl_read.sh
```

Make sure the script is readable and executable:

```bash
sudo chmod +x /path/to/rapl_read.sh
```

The source code for /path/to/rapl_read.sh is:

```bash
#!/bin/sh

MODE="$1"

if [ -z "$MODE" ]; then
    printf '%-20s; %-20s; %-15s; %20s; %20s\n' "name" "socket:domain_id"  "domain" "energy_uj"  "max_energy_uj"
    for f in `find /sys/class/powercap/intel-rapl\:* | grep -P "\d+"`; do
        name=`echo $f | rev | cut -d/ -f1 | rev`
        id=`echo $name | cut -d: -f2,3`;
        domain=`cat $f/name`
        energy=`cat $f/energy_uj`
        max_energy=`cat $f/max_energy_range_uj`
        printf '%-20s; %-20s; %-15s; %20s; %20s\n' ${name} ${id} ${domain} ${energy} ${max_energy}
    done
    exit 0
fi

for f in $(find /sys/class/powercap/intel-rapl\:* | grep -P "\d+"); do
    domain_name=$(basename "$f")
    case "$MODE" in
        -h|--help)
            echo "Usage: $0 [-n|--name | -m|--max | -i|--instant]"
            echo "  -n, --name      Print <name>-<domain>"
            echo "  -m, --max       Print max_energy_uj values"
            echo "  -i, --instant   Print current energy_uj values"
            exit 0
            ;;
        -n|--name)
            domain=$(cat "$f/name" | tr ' ' '-')
            echo "${domain_name}-${domain}"
            ;;
        -m|--max)
            cat "$f/max_energy_range_uj"
            ;;
        -i|--instant)
            cat "$f/energy_uj"
            ;;
        *)
            echo "Usage: $0 [-n|--name | -m|--max | -i|--instant]"
            exit 1
            ;;
    esac
done
```