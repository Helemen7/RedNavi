# Fan curve

The firmware of the card (SMU) runs the fan by itself: with its factory rules, or with a curve of five points that the driver hands over in the overdrive table. The curve then runs
in the firmware, so the fan keeps following the temperature whatever the driver does. Without the boot-arg and without a command the factory rules stay.

```
clang -O2 -Wall tools/rn_fan.c -framework IOKit -framework CoreFoundation -o rn_fan
sudo ./rn_fan read
sudo ./rn_fan "50:25 65:35 75:45 85:60 95:100"
sudo ./rn_fan factory
```

A point is the hotspot temperature in C and the fan speed in percent. `zero=0` at the end keeps the fan from stopping on an idle card, where the firmware allows that.

For every start of the machine, the same curve as a boot-arg, with commas instead of spaces:

```
rednavi_fan=50:25,65:35,75:45,85:60,95:100,zero=0
```

The driver sends it before macOS gets the framebuffer, so that the short flash that a table can cause falls on the boot screen. The property `fan-boot` says what became of it. A command
from user space replaces the curve until the next start.

What the driver checks before it sends anything (`RedNavi/rn_fan.h`, host test `tests/host/fan_test.cpp`):

- the limits come from the card's own power table, and limits that make no sense stop the command;
- temperatures rise, speeds do not fall, and the last point is at least 80 % at 100 C or less;
- the fan does at least 30 % at 75 C and 50 % at 85 C, also where these lie between two points; below the first point the card's lowest speed is counted;
- the table names only the fan settings, not clocks, voltage or the power limit.

Right after the table the driver gives the SMU its soft limits of the memory and graphics clocks again, as Linux does (`AMD_PP_TASK_READJUST_POWER_STATE` in `amdgpu_pm.c`). The
memory clock matters most: it is held at its top because the picture flickers when it changes at high refresh rates. The `fan` property has the memory clock before the table
(`uclk_before_mhz`), right after it (`uclk_table_mhz`) and with the limits given again (`uclk_limits_mhz`).

The table is read back afterwards. If the card does not show the curve, or a message fails on the way, it gets its factory rules again, and also when the machine is switched off or
restarted. The driver takes a curve as gone only when the card itself shows the factory rules: until then `restore_at_end` is 1 and they are sent again at the shutdown. An SMU that
does not answer gets no more messages until then. The state is the `fan` property of the `RedNaviProbe` node.

Layouts, offsets and the order of the messages follow Linux 6.17 (`smu13_driver_if_v13_0_0.h`, `smu_v13_0_0_pptable.h`, `smu_v13_0_0_ppt.c`), which are for SMU 13.0.0 and 13.0.10
(Navi 31 and Navi 32). Navi 33 (13.0.7) has other layouts, so the driver refuses the command there; the RX 7600 has `rednavi_fan_mode`. A
machine that boots with that boot-arg gets no curve from here.

## What was measured

RX 7700 XT (Gigabyte, SMU 13.0.10), 3440x1440 at 240 Hz unless it says otherwise, curve `50:25,65:35,75:45,85:60,95:100,zero=0`:

| | Factory rules | Curve |
|---|---|---|
| Light load | 78 to 80 C hotspot, 80 to 82 C memory, fan stopped (Minecraft, 60 Hz, 64 to 82 W) | 54 C hotspot, 768 rpm (desktop, 55 W) |
| Geekbench 7 (Metal) | from 77 to 85 C hotspot, 939 rpm, 233 W | from 57 to 65 C hotspot, 976 rpm, 228 W |

The two light loads are not the same program, so that row shows what the rules do, not a gain in degrees. In Geekbench the rise is 8 C both times: the curve starts from a cooler
card.

- The card takes the curve and follows it: with `45:30 60:45 72:60 80:75 90:100` 1750 rpm at 59 C and 1540 rpm at 55 C.
- Without the clock limits given again the picture flickered from the table until the restart. With them it flashes once when a table is sent and stays good. The memory clock was
  read 20 ms after the table each time: 2052 to 2211 MHz, and back at 2238 MHz within five seconds. That the table drops the soft limits fits both runs; the clock was not recorded
  in the first one.
- The boot-arg was in use on this card from 2026-12-27 01:32 to 21:22. `fan-boot` was read after two of the starts, on two builds: `curve sent`.

These runs were on trees from before 2026-12-27 17:41. Not run yet: this code on the current `main`, an RX 7800 XT, and Navi 31.
