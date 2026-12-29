# Discord closes when the microphone starts (Krisp on an AMD processor)

**This is not caused by RedNavi.** It happens on macOS with an AMD processor, whatever the graphics card.

## What you see

Discord closes or reloads as soon as the microphone starts with Krisp on: when you open the audio settings or join a voice channel. Started from Terminal, it may print
`Intel MKL ERROR: CPU 0 is not supported.`

## Why

Krisp, Discord's noise suppression, computes with Intel's MKL. MKL asks whether the processor is "GenuineIntel". Any other processor becomes type 0, for which the macOS build has no
code, and MKL ends the program.

## What to do

Do not turn Krisp on. In Discord's settings, under Voice & Video, set *Noise Suppression* to *Standard*. If *Krisp* is already on, the settings page itself can close Discord before
you can change it; a way out of that is not tested yet.

To keep Krisp, there is a separate tool: [krisp-amd](https://github.com/SzybkiPoPiwo/krisp-amd). It is not part of RedNavi, and it adds code to the running Discord client, which
Discord's terms may not allow. It has not been tested in a voice call yet.

## Tested

On a Ryzen 5 7500F with macOS 26.7.5 (2026-12-29):

- The regular client (0.0.429) and the Rust client (2.0.102170) both close when the microphone starts with Krisp on.
- The MKL of the regular client prints the error above in a small test program too, without Discord and without the graphics card. The MKL of the Rust client gives the same type 0.
- With *Standard*, a voice channel works in the Rust client.
