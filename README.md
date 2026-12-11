# mic-aec — Echo-Cancelled Mic

마이크에 들어간 스피커 소리를 실시간으로 제거해 주는 프로그램입니다.
스피커로 게임·음악·통화 소리를 들으면서 디스코드 등으로 말해도, 상대방에게 그 소리가 되돌아가지 않습니다.

Removes the speaker sound that leaks into your microphone, in real time, using
WebRTC's echo canceller (AEC3). Works on Linux (PipeWire) and Windows.

## 동작 방식

1. 실제 마이크 소리와, 스피커로 나가는 소리를 함께 받습니다.
2. 10 ms마다 WebRTC AEC3가 둘을 비교해 마이크 신호에서 스피커 소리를 빼냅니다.
3. 처리된 소리를 가상 마이크로 내보냅니다. 앱에서 그 가상 마이크를 고르면 됩니다.

다른 앱의 오디오 출력 설정은 바꿀 필요가 없습니다.

## Windows

[Releases](../../releases)에서 `mic-aec-windows-x64.zip`을 받아 `mic-aec.exe`를 실행하세요. 설치는 필요 없습니다 (Windows 10/11 x64).

1. 무료 가상 오디오 케이블 **[VB-CABLE](https://vb-audio.com/Cable/)** 을 먼저 설치합니다.
   Windows는 드라이버 없이 가상 마이크를 만들 수 없어서 필요합니다.
2. `mic-aec.exe`에서 마이크 = 실제 마이크, 스피커 = 듣는 장치, 출력 = **CABLE Input**.
3. 디스코드 등에서 입력 장치를 **CABLE Output**으로 선택합니다.

## Linux (PipeWire)

필요한 패키지 (Arch 기준): `pipewire`, `webrtc-audio-processing-1`, `qt6-base`, `libpulse`(pactl)

    make
    make install        # ~/.local/bin 에 mic-aec, mic-aec-gui 설치, 앱 메뉴 등록

- `mic-aec-gui` — 설정 창 + 트레이 아이콘
- `mic-aec -v` — 명령줄 버전 (`mic-aec --help`)

**"Echo-Cancelled Mic"** 입력 장치가 생기며, 앱에서 이것을 마이크로 고르면 됩니다.

## 설정

| 항목 | 설명 |
|---|---|
| 에코 제거 | 끄면 원본 그대로 출력 (비교용) |
| 잡음 제거 | 끄기 ~ 매우 강하게 |
| 마이크 게인 | -20 ~ +20 dB |
| 자동 음량 조절 / 하이패스 | 켜기·끄기 |
| 상태 | 레벨 미터, 스피커→마이크 지연, 에코 감소량 |

## Windows 버전 빌드 (Linux에서 크로스 컴파일)

mingw-w64, python3, git 필요.

    cd windows
    ./build-deps.sh     # 최초 1회: WebRTC를 Windows용으로 빌드
    make                # → windows/mic-aec.exe

## 라이선스

MIT. 포함된 외부 구성요소의 라이선스는 [third_party](third_party/) 참고.
