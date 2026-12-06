# ElevSafe 경진대회 실물 시연

## 준비

- ESP32의 GPIO25에 서보 PWM, GPIO26·27에 OPEN·CLOSE를 연결한다. 서보의 외부 5V와 USB 전원은 분리하고 GND를 공통 연결한다. 배선을 바꿀 때는 두 전원을 뽑는다. [배선과 펌웨어](../../firmware/boards/esp32_devkitc/README.md)
- 사용할 녹화 회차에 맞는 cfg와 출처가 일치하는 배경 맵을 준비한다. cfg의 `background.map_path`는 cfg 위치를 기준으로 읽는다. PCR만 바꾸고 cfg와 맵이 같으면 Backend를 유지할 수 있다. cfg 또는 맵 파일 자체를 변경하면 Backend를 재시작한다.
- 물리적으로 완전히 닫힌 상태와 기구물 주변을 확인한다. USB-C를 먼저 연결하고 서보 어댑터를 나중에 연결한다. Radar Emulator의 TCP 서버를 열고 PCR 프레임 송신은 일단 대기한다.

## PowerShell 두 창

저장소 루트에서 실행한다. 아래 파일 경로를 준비된 실행 파일·녹화 설정으로 지정한다. 후보 SHA-256을 따로 받았다면 `-ExpectedBackendSha256`으로 확인할 수 있다.

~~~powershell
# 1번 창
$backend = Read-Host '최종 elevsafe_backend.exe 경로'
$cfg = Read-Host '녹화 회차 cfg 경로'
.\deploy\exhibit\Start-ElevSafe.ps1 -BackendExe $backend -SignalConfig $cfg -ComPort COM5 -RadarPort 29172
~~~

로컬 화면에는 Backend의 `ws://127.0.0.1:8080/radar`를 쓰는 기존 Frontend 빌드가 필요하다. 다른 WebSocket 포트를 사용할 때는 화면 빌드의 연결 주소도 일치시킨다.

~~~powershell
# 2번 창, 로컬 관제
$frontend = Read-Host '로컬 관제 build 디렉터리'
.\deploy\exhibit\Start-Bridge.ps1 -Local -FrontendBuild $frontend
# 브라우저에서 http://127.0.0.1:13000/ 열기
~~~

학교 관제를 쓸 때는 두 번째 창에서 대신 아래를 실행한다. Node.js 20 이상과 기존 Bridge 의존성 `ws`가 필요하다. 키는 가려진 프롬프트에 입력하거나 승인된 전달 방식으로 `REMOTE_URL`을 제공한다.

~~~powershell
# 2번 창, 학교 관제 표시
$ingest = Read-Host '학교에서 제공한 /ingest 주소, 키 제외'
.\deploy\exhibit\Start-Bridge.ps1 -School -IngestEndpoint $ingest
# 학교에서 제공한 관제 웹 주소 열기
~~~

`/ingest`는 화면 표시용이다. 학교 원격 제어는 별도 `/control-link`, 인증된 관제 화면, Bridge 토큰과 독립적인 loopback 토큰이 모두 제공된 경우에만 두 창의 명령에 `-RemoteControl`을 추가한다. 이때 두 창의 `CONTROL_LOCAL_TOKEN`은 같은 승인된 값이며, Bridge 창에 `CONTROL_REMOTE_URL`과 `CONTROL_BRIDGE_TOKEN`도 필요하다. 기본은 WSS다. 학교 원격 실물 제어는 미검증이다. [학교 배포와 인증](../README.md)

## 재생

1. Backend 콘솔에서 ESP32 IDENTITY `0x000202`를 확인한다. 실제 문을 닫은 상태에서 두 버튼을 약 3초 함께 눌렀다 놓아 CLOSED를 선언한다.
2. 첫 PCR을 처음부터 재생한다. 동기화는 유효한 새 B 관측을 기다린다.
3. PCR을 바꾸려면 문을 완전히 닫고 관제 CLOSED를 확인한 뒤 관리자 제어권을 해제한다.
4. 기존 Radar TCP 세션이 끝나도록 재생을 종료한다. Emulator가 연결만 유지하면 그 연결을 끊되 재접속할 TCP 리스너는 유지한다.
5. `INHIBIT confirmed`를 확인한 뒤 다시 CLOSED를 선언한다. `ready for next replay`가 나오면 새 PCR을 재생한다. 단순 재연결이나 같은 연결의 반복만으로는 재무장되지 않는다.

## 종료

구동이 멈추면 Backend 콘솔에서 Ctrl+C를 누르고 `INHIBIT confirmed`와 종료를 확인한다. 그다음 두 번째 창에서 Ctrl+C로 Bridge나 로컬 정적 서버를 종료한다. 최종적으로 서보 어댑터, USB-C 순으로 분리한다. INHIBIT 확인이 없거나 걸림·소음·정체가 발생하면 서보 어댑터를 먼저 분리한다.