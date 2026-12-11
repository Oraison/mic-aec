# Third-party components

| Component | Used in | License |
|---|---|---|
| [webrtc-audio-processing](https://gitlab.freedesktop.org/pulseaudio/webrtc-audio-processing) 1.3 (WebRTC AEC3) | statically linked into `mic-aec.exe`; system library on Linux | BSD-3-Clause + WebRTC patent grant |
| [Abseil](https://github.com/abseil/abseil-cpp) 20230125.1 | statically linked into `mic-aec.exe` | Apache-2.0 |
| MinGW-w64 runtime / winpthreads | statically linked into `mic-aec.exe` | see COPYING.MinGW-w64-runtime.txt |
| KDE Breeze icon `audio-input-microphone` | `windows/res/app.ico` | LGPL-3.0-or-later |
