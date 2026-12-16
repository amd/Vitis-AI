# DDR bandwidth profiling — VEK385 (Versal 2VE T50)

XSDB Tcl to measure DDRMC5E traffic on VEK385 RevB during inference (or any DDR-heavy workload).

`mc_read_ddr_bandwidth.tcl` puts the DC monitors in **single-shot** mode so CAS counters accumulate for the run. It waits until traffic exceeds the rate threshold, writes one CSV row every 300 ms, and stops after consecutive idle polls. Bytes come from `reg_config0.width_per_ch` × BL16.

---

## Scripts

`mc_read_ddr_bandwidth.tcl` — unlock NPI, stop scrub, enable single-shot counters, wait for traffic, log CSV, print a summary.

---

## Hardware (VEK385 / T50)

| Item | Value |
|------|--------|
| Device | Versal 2VE T50 Rev B — **ve2-xc2ve3858** |
| DDR controllers | **5** (DDR0–DDR4) |
| XSDB target | DPC — `target -set -filter {name =~ "*DPC*"}` |

**DDRMC5E bases:** DDR0 `0xF6540000`, DDR1 `0xF6630000`, DDR2 `0xF6B70000`, DDR3 `0xF6EC0000`, DDR4 `0xF6FA0000`

**Registers (`mc_read_ddr_bandwidth.tcl`):**

- `reg_config0` `base + 0x0220` — `num_ch`, `width_per_ch`
- DC0: ctrl `+0x105C`, READ `+0x1070`/`+0x1074`, WRITE `+0x1078`/`+0x107C`
- DC1 if two channels: ctrl `+0x10B0`, READ `+0x10C4`/`+0x10C8`, WRITE `+0x10CC`/`+0x10D0`
- `*_hi` [15:0] = CAS [47:32]; bit 16 = overflow (counter saturates)

For **x4 AIE** studies, compare **DDR0–DDR3**; DDR4 may carry more host/CMA traffic.

---

## Prerequisites

- Linux from **OSPI + SD** (NFS root adds extra DDR traffic).
- XSDB over JTAG. `source` the Tcl from this directory.

---

## Workflow

```tcl
connect
# optional: set DDR_BW_MIN_ACTIVE_GBPS 0.2
source mc_read_ddr_bandwidth.tcl
```

Start the workload on Linux at any time; the script waits.

```bash
ml_vart --app-config /etc/vai/ml_vart/json_configs/ml_vart_config.json --benchmark --runs 5000
```

### Start / stop

1. Poll every `DDR_BW_POLL_MS` (default **30** ms).
2. Start when per-poll rate > `DDR_BW_MIN_ACTIVE_GBPS` (default **0.2 GB/s**). Baseline is the last idle sample.
3. Stop after `DDR_BW_IDLE_POLLS` polls (default **30**, about **1 s**) at or below that rate.

Idle Linux still generates some DDR traffic, so stop is a rate threshold. A quiet gap shorter than about 1 s does not end the capture. Override with `DDR_BW_IDLE_POLLS`.

### Output

Console: per-channel Read/Write CAS and bytes on all **5** MCs. `width_per_ch=1` → 32-bit → 64 B/CAS; `=2` → 16-bit → 32 B/CAS.

CSV `vek385_ddr_capture_<YYYYMMDD_HHMMSS>.csv`, one row every **300 ms**:

- `*_RD_MB` / `*_WR_MB` — MB in that 300 ms slot
- `AVG_BW_GBPS` — rate for that slot
- `Total_Incremental_GB` — cumulative GB since traffic started

A slot at or below `DDR_BW_MIN_ACTIVE_GBPS` is held. If traffic returns above the threshold, the held rows are written; if capture stops on idle, they are dropped.

---

## Optional variables

Set in xsdb before `source`.

| Variable | Default | Purpose |
|----------|---------|---------|
| `DDR_BW_POLL_MS` | `30` | Poll period (ms) for start/stop |
| `DDR_BW_CSV_INTERVAL_MS` | `300` | CSV row period (ms) |
| `DDR_BW_MIN_ACTIVE_GBPS` | `0.2` | Busy/idle rate threshold (GB/s) |
| `DDR_BW_IDLE_POLLS` | `30` | Idle polls before stop (~1 s at DDR_BW_POLL_MS=30) |

After programming, the script checks `sngl` and `enable` are 1. It warns if a counter decreases or the overflow flag is set.

---

## Notes / limitations

- **BW duration is application wall time**, not inference-only time. It includes host processing around each run, not just NPU execute.
- **Model init and load** sit in that span. Load traffic starts the capture (rate > 0.2 GB/s). For a large model this can be > 1s and will pull the reported average BW down, especially on short jobs.
- Run at least **1–2 minutes** of inference for a usable estimate. Use a longer `--runs` count for larger models so load is a small fraction of the span.
- **Total bytes transferred is the reliable figure** (accumulated CAS). For inference bandwidth without load/app overhead:

  \(\text{BW} = \text{total bytes} / (N_{\text{runs}} \times t_{\text{per inference}})\)

  Use the per-inference time from `ml_vart --benchmark`, not the Tcl BW duration.
- Average BW from the script can still shift slightly with start/stop poll timing and extra DDR from the boot/rootfs path (for example NFS).

---

## References

- AMD Versal ACAP documentation — DDRMC5E DC performance monitors (NPI).
