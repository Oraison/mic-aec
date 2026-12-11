# mic-aec for Windows

Removes speaker sound that leaks into the microphone (WebRTC AEC3), like the
Linux version. Single `mic-aec.exe`, no installer, Windows 10/11 x64.

## Use

1. Install **VB-CABLE** (free virtual audio cable): https://vb-audio.com/Cable/
   Windows cannot create a microphone device without a driver, so the cleaned
   audio is played into "CABLE Input" and apps record from "CABLE Output".
2. Run `mic-aec.exe` and pick:
   - 마이크: your real microphone
   - 스피커: the speakers/headset you listen on
   - 출력: CABLE Input (VB-Audio Virtual Cable)
3. In Discord, OBS, ... set the microphone to **CABLE Output**.
   Don't make CABLE Output the Windows default mic if you use "시스템 기본값" for
   the mic in mic-aec (it refuses to loop on itself).

Settings: `HKCU\Software\mic-aec`. Autostart: `HKCU\...\CurrentVersion\Run\mic-aec`.

## Build (from Linux)

    ./build-deps.sh   # once: WebRTC APM cross-built with mingw-w64 (needs python3, git)
    make
