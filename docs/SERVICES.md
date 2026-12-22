# System services

The native replacements for the console's system libraries, except graphics (RENDERER.md) and SPURS (SPURS.md). Structure offsets were read out of
the engine's own code; the addresses are in the comments of each file. "From memory" marks numbers that the engine does not confirm.

| File | What |
|---|---|
| `save_store.*`, `savedata.cpp` | saves on disk; cellSaveData protocol |
| `audio_out.*`, `audio.cpp` | Windows output and block clock; cellAudio, cellAudioOut |
| `ac3.*`, `h264.*`, `codecs.cpp` | movie sound, movie pictures; cellAdec, cellVdec |
| `trophy_store.h`, `trophy.*` | definitions, local progress, notices; sceNpTrophy |
| `sysutil.*` | system events, on-screen keyboard, libc heaps, cellRtc, brightness, console id |
| `offline.cpp` | network, PSN, browser, microphone, voice chat, keyboard, mouse |
| `fiber.cpp` | host stacks for the engine's own cooperative threads |
| `dialogs.*` | native text field and "choose a save to delete" |

## Saves
`userdata/dev_hdd0/home/00000001/savedata/BCES00081-KILLZONE2/`: plain files plus a regular PARAM.SFO. A save is prepared in `<name>.tmp`, flushed,
renamed to `<name>.new` (from that moment it counts) and swapped in. After a crash the next access finishes or discards it. The engine sees the same
callbacks, sizes and errors as on the console. A save that the game gives up halfway changes nothing (a PS3 would keep the damaged one).
The profile, the checkpoint (501,008 bytes), the section save and the icons are written and read back by the engine.

## Audio
- cellAudio: 8 ports, rings of 256-sample blocks. Order per tick: take block n, publish n, send the events. The movie mixer fills the block it was
  just told about, so it is heard one ring (43 ms) later; the port's time stamps say so and the player uses them.
- Output: WASAPI shared mode at 48 kHz, one thread with "Pro Audio" priority. The tick rate follows the sound card (changes of at most 0.5 %, in practice
  below 0.01 %), so nothing is resampled and nothing drifts. Reserve: 1.5 engine periods of Windows + 6.7 ms = 22 ms with the usual 10 ms period.
  It grows by 2 ms if the device ever runs dry. A changed or unplugged device is reopened; without one the clock keeps running.
- The engine is told how many channels the Windows device has (2, 6 or 8) and mixes for that. Dolby Digital and DTS are not offered.
- 7.1: the console has the sides at channels 4 and 5 and the back at 6 and 7, Windows the back first; `mix_down` swaps them.
- Two-channel output folds centre and surrounds in at -3 dB. The movie player needs this: it spreads stereo movies over four channels.
- A limiter keeps sums above full scale from clipping. Below full scale samples pass unchanged.
- `KZ_MUTE=1` plays silence, `KZ_AUDIO_DUMP=file` records the 8-channel mix. The log shows the level of every channel, underruns and clock every 10 s.
  `KZ_AUDIO_CHANNELS=2`, `6` or `8`: what the game is told, whatever the device has.

## Movies
H.264 1280x720 (720x480 for the dummy) at 29.97 or 30 fps, AC-3 5.1 at 448 kbit/s (stereo for the dummy).
- Pictures: the decoder that is part of Windows, in its low-latency mode, some 700 pictures/s in software. Windows "N" editions need the Media Feature Pack.
- Sound: own AC-3 decoder written from ATSC A/52, because current Windows versions no longer contain one. 48 kHz only.
- Stereo is the matrix fold-down Lt/Rt with fixed -3 dB weights, scaled by 0.414. This is what a PS3 does, see below.
- **Checked against `KILLZONE2_PS3.mp4`**, a recording of a real PS3: the samples line up over three minutes; a fit of the recording with the decoded
  5.1 channels leaves 0.4 to 1 % of its energy unexplained (AAC); loudness within 2.8 % in every quarter second compared. Picture 1800 has a correlation of
  0.9997 with the recording and the same black level and colours (BT.709, studio range to full range).

## Trophies
52 definitions from the disc's TROPHY.TRP, progress as text in `userdata/dev_hdd0/home/00000001/trophy/`. The platinum trophy follows by itself.
`trophy_take_notice()` (trophy.h) hands the renderer name, text, grade and icon for a notice; nothing shows them yet.

## System events
`sysutil_request_exit()` (window closed, Ctrl+C) and `sysutil_menu(open)` queue the events 0x101 and 0x131/0x132; the engine gets them at its next
cellSysutilCheckCallback. `video_gamma()` is the brightness setting for the renderer.

## Offline
The state is "no cable, not signed in, nothing plugged in". Nothing opens a connection. Choosing the online mode in the main menu leads to the console's
network dialog, which reports "cancelled", and the engine returns to its menu. The PSN, browser and microphone answers behind that point have not been
reached in a run; their error numbers are from memory except the ones the engine compares with.

## Cooperative threads
The routine at 0x71F24, formerly taken for a C++ exception, switches register sets and stacks: during physics the main thread runs up to five work
functions that wait for jobs in turn. The recompiler now recognises the save and restore routines by their code, and fiber.cpp gives each context a host stack.

## Diagnosis
`KZ_PAD="12:cross,15.5:down*3"` presses buttons at given seconds, `60:quit` asks the game to quit (real controllers are left alone unless `KZ_PAD_REAL` is set), `70:walk~8` holds a stick or button for 8 s (walk, back, stepl, stepr, lookl, lookr, looku, lookd);
`KZ_PAD_LIVE=file` holds the words that stand in the file (walk, lookr, start ...), to steer a running game;
`KZ_PROFILE="60,20,file"` samples all threads from 60 s on for 20 s; `KZ_STACKS=20` writes every thread's guest call stack after 20 s; `KZ_DUMP_MEM=1` adds
the memory that registers point to when the program stops.

## Tests
`tests/services/run.sh [name]`, 30 s, muted:

| Test | What |
|---|---|
| store | 228 power cuts, at every step of a save and at every step of the repair after it: always the complete old or new save |
| savedata | the callback protocol with the engine's offsets; missing, damaged and abandoned saves |
| mix, clock, ring | fold-down values, limiter; ten simulated minutes with sound cards up to 300 ppm off; live ring, events and time stamps with all CPU cores busy |
| ac3, video | all frames of three movies; loudness and a picture against the PS3 recording; damaged data |
| trophies, system, fibers | progress across restarts; events, offline answers, heaps; 1,200 cooperative functions through the engine's own routines |

## Open
- 5.1 and 7.1 output are measured, but have not been listened to on real speakers.
- The menu music differs from the PS3 recording in mix and polarity. It comes from the engine's own synthesizer on the SPU, not from this code; not analysed.
- Parental, network and PSN error numbers as said above; sizes and version fields of the decoder queries, which the player does not read.
- The save indicator icon and the trophy notice need the renderer.
- Not implemented by the Windows target, because no code in the executable calls them (see [macOS service coverage](MACOS.md#native-service-coverage) for the headless offline implementations): cellHttp (12 functions), six socket functions, `cellGcmSortRemapEaIoAddress`, `_cellGcmFunc15`,
  `sys_prx_register_library`. `cellGcmSetFlipImmediate` (one caller, 0x38FC50) belongs to gcm.cpp. Each stops the program with its name.
