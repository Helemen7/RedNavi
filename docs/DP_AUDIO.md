# Sound over DisplayPort

The speakers of a DisplayPort monitor as an output of macOS: two channels, 48 kHz, 24 bits. Heard on a Gigabyte RX 7700 XT with an iiyama PL3486WQ on DP-1 (2026-12-23, `docs/logs/navi32/rx7700xt-gigabyte/macOS/displayport-modes/sound.txt`), at 3440x1440 at 60 Hz and at 240 Hz with DSC. On an RX 7800 XT (2026-12-27, DisplayPort, 1920x1080 at 144 Hz) the output appears in macOS, a system sound plays to its end and the card reads the ring at 47,999 frames a second, but nobody has listened to it yet. Nothing else was tested: no HDMI, no hot plug, no sleep.

macOS has no driver for the HD Audio function of the card (`1002:AB30`), and IOAudioFamily is not in the boot kernel collection, so OpenCore cannot inject a kext that needs it. The work is split in three:

1. `RedNavi/kern_audio.cpp`, class `RedNaviAudio`, on PCI function 1: controller, codec, and one ring buffer of 64 KB that plays in a loop. It touches nothing before the first program plays. No interrupts.
2. `RedNaviProbe::audioPipe`: the sound's clock, endpoint 0 and the audio packets in the DisplayPort stream. It is set again after every mode change while something plays.
3. `RedNaviAudio/`: a CoreAudio plug-in (AudioServerPlugIn). It maps the ring buffer, writes the mixed sound into it, and derives the clock from the position the controller reports. Volume and mute are done in the plug-in.

The device in the list of outputs is called "Monitor DisplayPort". It is there while a monitor on DisplayPort takes sound: the plug-in asks the driver every two seconds, shows the output at once and takes it away after three answers without such a monitor, for example with the monitor on HDMI.

## Build and install

```
make audio
sudo cp -R build/Release/RedNaviAudio.driver /Library/Audio/Plug-Ins/HAL/
sudo chown -R root:wheel /Library/Audio/Plug-Ins/HAL/RedNaviAudio.driver
sudo killall coreaudiod
```

To remove it, delete that folder and restart `coreaudiod` the same way.

## When there is no sound

`ioreg -rc RedNaviAudio` has the state in `audio-state`: "not used yet", "no monitor on DisplayPort that takes sound" (also when the EDID has no linear PCM), "the display side is not up", or what is playing. The user client has four methods for finding faults that only root may call: codec verbs, controller registers, and a fixed list of display registers (`rn_audio.h`).
