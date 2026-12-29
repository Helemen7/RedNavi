# Brightness of the monitor

With `rednavi_brightness=1` the brightness slider of macOS (Control Center, System Settings) moves the brightness of a monitor on DisplayPort that answers DDC/CI. Without the boot-arg
macOS has no slider for the monitor, and nothing is sent to it.

## How macOS reaches the monitor

macOS does not send DDC/CI itself. It looks for a HID device of the USB monitor class (usage page 80h) with the VESA brightness control (page 82h, usage 10h), the interface of Apple's
own displays, and finds the one that belongs to a display by a container ID. The driver gives it both, before the framebuffer is registered, because the framebuffer reads the EDID
once:

- `RedNaviProbe::monitorStart` adds a DisplayID extension with a container ID (data block 29h) to the EDID that the framebuffer passes on (`fb-edid`). The ID is made of "RNAVI" and the
  manufacturer and product number of the monitor. `edid` stays as the monitor gave it.
- `RedNaviMonitor` (`kern_monitor.cpp`), an `IOHIDDevice`, has the same ID in `kUSBContainerID`. It answers macOS at once. A thread of its own passes the newest value on, because a
  DDC/CI message takes about 50 ms and a moving slider sets many.
- `rn_display_ddc` sends one AUX request and holds the mode lock for that request only, so a page flip or a mode change does not wait for a slow monitor.

A monitor may put a request off, take it in part, refuse it or not answer. `rn_ddc.h` handles that, and `tests/host/monitor_test.cpp` runs it against a pretended monitor. Whatever the
monitor does, setting a value ends after about 0.4 seconds and a question after about 0.9. A value that does not get through, as during a mode change, is sent again for six seconds.

The kext depends on `IOHIDFamily` now, also without the boot-arg. OpenCore needs it in the boot kernel collection, where it is on macOS 26.7.5.

`IOHIDDevice` in macOS 26 has two virtual methods that MacKernelSDK does not declare, in slots the SDK calls reserved (16 and 17). The kext overrides neither, and OpenCore fills them in
when it links the kext; this was checked in the injected kernel collection. The driver compares the size of the class with the one it was built for, and starts no device when they
differ.

## What became of it

`monitor-hid` on the `RedNaviProbe` node is `started`, or `not started:` with a code:

| Code | Meaning |
|---|---|
| `0xe00002c0` | no monitor on DisplayPort, or it refuses DDC/CI (some have a switch for it in their menu) |
| `0xe00002d6` | the monitor does not answer |
| `0xe00002c2` | the answer makes no sense, or the EDID has no room for a container ID or names one already |
| `0xe00002c7` | this macOS has another `IOHIDDevice` than the one the kext was built for |

`monitor-brightness` on the `RedNaviMonitor` node:

| Key | Meaning |
|---|---|
| `asked` | what macOS wants, 0 to 100 |
| `sent`, `max` | the last value the monitor took, and the end of its scale |
| `monitor-says` | what it answered when it was asked half a second after the last value; missing when it did not answer |
| `messages`, `failed` | how many it took, and how many did not get through |

## What was measured

One start on a Gigabyte RX 7700 XT with an iiyama PL3486WQ at 3440x1440 and 240 Hz, macOS 26.7.5 (`docs/logs/navi32/rx7700xt-gigabyte/macOS/displayport-modes/brightness.txt`):

- Five values set in macOS all reached the monitor, which answered with the same number each time. macOS has a curve of its own: 20, 50, 80 and 60 % are 12, 30, 64 and 40 at the monitor.
- With the brightness moving for six seconds, macOS set 654 values and the monitor took 116 messages. None failed, and the last value was the one the monitor had.
- A scrolling window kept its 239 pictures a second meanwhile, the same as with the brightness at rest.

On an RX 7800 XT with an AOC F24G3xTF at 1920x1080 and 144 Hz, macOS 26.7.3 (2026-12-29):

- The kext starts with and without the boot-arg. Values from 0 to 100 % reach the monitor, which answers with the same number.
- 601 values in six seconds gave 145 messages, none failed.
- A mode change to 60 Hz and back while the brightness moved: 130 messages, none failed, and the last value was the one the monitor had.
- Once a change from 0 to 60 % did not get from macOS to the driver (`asked` stayed at the old value). Three more tries worked; the cause is not known.

Not run on hardware: a monitor that puts off, refuses or does not answer (only in the host test), a cable plugged in later, sleep, and the teardown.

## Limits

- The slider does not notice the buttons of the monitor.
- The monitor is asked once, when the driver starts. One that is plugged in later gets no slider. After a change of the monitor the values go to the new one, on the scale of the first.
- Not on HDMI, and not on the RX 7600, whose DisplayPort output goes through other code.
