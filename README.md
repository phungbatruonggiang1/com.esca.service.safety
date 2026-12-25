# ESCA safety and power services

The M7 domain of the platform (SDD-71 to SDD-74 in `meta-sparc-esca/docs/sdd/dx-u2100`).

| Service | D-Bus | Does |
| --- | --- | --- |
| `esca-healthd` | `vn.sparc.esca.Health1` | Thermal zones, INA3221 rails, CPU/GPU load, memory and PSI at 1 Hz (2 Hz at L1+); history 10 min fine, 24 h coarse; the state every service reports |
| `esca-guardd` | `vn.sparc.esca.Guard1` | Level L0–L3 from rules with hysteresis (L3 latches); a decision on every hardware write from `policy.json`; asks the user through Notification1 for `confirm`; L3: log flush, countdown, shutdown |
| `esca-logd` | `vn.sparc.esca.Log1` | Event Log: JSON lines chained by SHA-256, critical kinds synced at once, 16 × 4 MB segments, pstore collected at start, export |
| `esca-powerd` | `vn.sparc.esca.Power1` | Modes from `/etc/nvpmodel.conf`, the mode for the level, CPU/GPU caps, GPU budgets by priority, orderly shutdown, shutdown after ignition off |

Rules: `data/defaults/guard/rules.d/` (thermal, memory). Policy:
`data/defaults/guard/policy.json`; a site copy in `/etc/esca/guard/policy.json` wins.

## Build and test

    cmake -B build && cmake --build build
    ./build/safety-test                  # rules, policy, Event Log, history, collectors, budgets
    test/integration.sh build            # the four services together on a private session bus

Needs libesca-core. Built by the `esca-safety` recipe in meta-sparc-esca.
