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

## 공통 시연 모드

`Start-ElevSafe.ps1`을 인자 없이 실행하면 같은 위치의 고정 `scenario-map.json` 또는 아래 폴더 구성을 읽고
Radar Emulator를 `--exhibit`로 시작합니다. Emulator의 Default record 또는
Launchpad에서 시나리오를 한 번 선택합니다. 시연 모드의 Launchpad 선택은 버튼을 놓아도 유지됩니다.
같은 파일을 새 PCR 세션으로 시작하려면 **Replay selected scenario**를 누릅니다.
FPS 기본값은 20이며, 승인 후 첫 재생은 0번 프레임에서 시작합니다.

시연 모드 제어 인터페이스는 `127.0.0.1:19800`의 `/v1` 경로를 사용합니다.
런처가 매 실행마다 생성하는 인증값은 Emulator의 환경 변수로 전달됩니다.
기존 HTTP 8000 상태 확인과 TCP 29172 레이더 패킷은 계속 사용할 수 있습니다.
새 선택에서 Emulator가 이전 TCP 연결을 끊고 새 연결을 준비합니다. 선택·송출 상태와
요청 번호가 분리되고, 승인 요청 번호가 현재 선택과 같을 때만 첫 프레임을 보냅니다.
런처가 연결을 잃으면 승인 유효기간이 끝나고 Radar TCP 연결을 닫습니다.

### 팀원 PC 준비

Windows x64, PowerShell, Visual C++ v14 x64 Redistributable, Node.js 20 이상,
OpenGL을 지원하는 그래픽 드라이버, ESP32의 CP210x USB Serial 드라이버와 USB 데이터
케이블을 준비합니다. 개발 도구는 사전 빌드된 팀 패키지 실행에 필요하지 않습니다.
동일 ESP32의 Serial IDENTITY는 `0x000202`여야 합니다. Stage 25 정식 실물 이미지는
초기 OPEN 1300 ms, 초기 CLOSE 2350 ms를 사용합니다. 같은 IDENTITY를 사용하는 이전
시험 이미지가 있으므로 보드의 설치 이력도 확인합니다. 이 패키지는 펌웨어를 변경하지 않습니다.

공식 저장소에서 직접 준비할 때는 저장소 루트에서 `npm install --prefix deploy/bridge --ignore-scripts`로
Bridge 의존성을 설치합니다. 팀 패키지에는 동일한 의존성이 들어 있습니다.

팀 패키지와 공식 저장소는 아래와 같은 디렉터리 배치를 사용합니다.

~~~text
deploy/
  bridge/                       기존 Bridge와 ws 8.22.1
  relay/                        Bridge가 가져오는 transport.js, control.js
  exhibit/
    Start-ElevSafe.ps1
    Start-Bridge.ps1
    scenario-map.json
    config.local.example.json
    config.local.json           담당자가 별도 전달받아 넣는 설정
    backend/elevsafe_backend.exe
    emulator/bin/radar-emulator/radar-emulator.exe
    emulator/bin/radar-emulator/imgui.ini
    emulator/asset/font/fa-solid-900.ttf
    config/r03/elevator_3rd.cfg
    config/data/background/elevator_3rd_bg.csv
    recordings/r03/s3-7_t01/s3-7_t01.pcr
    recordings/r03/s4-4_t01/s4-4_t01.pcr
~~~

실제 PCR, 바이너리, cfg·맵, 토큰은 승인된 팀 내부 경로로 받습니다. 녹화 데이터와
프로필, 개인 설정은 Git에서 제외됩니다. `config.local.example.json`을
`config.local.json`으로 복사하고 승인된 값을 채웁니다. `comPort`를 비워 두면
CP210x 후보가 한 대일 때만 자동 선택합니다. 그 외에는 장치 관리자에서 확인한 COM
번호를 입력합니다. 자동 시연 모드는 Radar TCP 29172, 관제 WebSocket 8080,
Emulator HTTP 8000, 시연 제어 포트 19800을 사용합니다.

기존 승인된 `/ingest` 주소와 INGEST_KEY를 설정하면 Bridge가 반복 입력 없이 접속합니다.
`remoteControl`은 승인된 `/control-link`와 서로 다른 Bridge·loopback 토큰이
제공된 환경에서만 켭니다. Backend와 Bridge가 같은 파일에서 같은 loopback 토큰을 읽습니다.
제어 경로는 기본적으로 WSS를 사용합니다. 기존 시연망에서 명시적으로 승인된 경우에만
`allowInsecureDemo`를 사용합니다. 비공개 설정을 공개 ZIP·Git·로그에 포함하지 않습니다.

### 실행과 PCR 전환

전달받은 config.local.json을 deploy/exhibit 폴더에 넣으면 됩니다.

시연 모드의 기본 루프 설정은 `Stop at end`입니다. 마지막 프레임은 한 번 보내고
현재 재생은 완료됩니다. 이전 장면을 다시 보려면 `Replay selected scenario`를 눌러
새 승인과 첫 프레임을 기다립니다. 단순 TCP 재연결과 lease 갱신은 재생을 재시작하지
않습니다. 완료된 장면에서 위험 HOLD가 남았다면 기존 정상 전환 조건을 확인합니다.

폴더를 어디에 복사하든 패키지 루트에서 PowerShell 창 두 개를 열어 각각 실행합니다.

~~~powershell
powershell.exe -NoProfile -File .\deploy\exhibit\Start-ElevSafe.ps1
powershell.exe -NoProfile -File .\deploy\exhibit\Start-Bridge.ps1
~~~

1. 기존 배선과 전원 순서를 확인합니다. 실제 문이 닫혀 있을 때 GUI에서 S3-7 또는 S4-4를
   선택합니다. Backend의 PID와 준비 안내가 나오면 두 물리 버튼을 함께 눌러 CLOSED를 선언합니다.
2. 같은 설정의 다음 PCR을 선택하기 전 실제 문을 완전히 닫고 관리자 제어권을
   해제합니다. 선택 후 이전 연결의 INHIBIT를 확인하고 CLOSED를 다시 선언합니다.
   `ready for next replay` 이후 같은 PID가 다음 PCR 송출을 승인합니다.
3. 다른 cfg·맵은 기존 Backend를 정상 종료하고 이번 종료의 INHIBIT와 포트 해제를
   확인한 다음 새 PID로 시작합니다. 실제 CLOSED를 다시 선언해야 송출이 승인됩니다.
   기능 검증용 매핑에는 3차 S3-7·S4-4와 5차 S4-5가 등록되어 있습니다.
4. 종료할 때는 Backend 쪽 PowerShell에서 Ctrl+C를 누르고 이번 종료의
   `INHIBIT confirmed` 메시지를 확인합니다. Bridge 창도 Ctrl+C로 종료합니다.
   확인이 누락되거나 기구물에 이상이 있으면 서보 외부 전원을 분리합니다.

### 빌드와 검증

- ElevSafe 통합 기준은 `43ffd85ee22f88bf49e3b1bc177b083d71230706`입니다.
  VS 2022 Developer PowerShell에서 루트 CMake를 Release x64로 빌드하고
  `ctest --test-dir <build> -C Release --output-on-failure`를 실행합니다.
  `node --test deploy/exhibit/scenarios.test.js`로 시나리오 매핑과 전환 보호를 검사합니다.
- Radar Tools 포크 기준은 `35900c37d5d877e40a9ae7235bcefd8ab59dd36c`입니다.
  시연 모드 변경을 포함해 `MSBuild .\sg-radar-tools.slnx /p:Configuration=Release /p:Platform=x64`로
  빌드합니다. 이 두 버전은 `/v1` 송출 승인 계약을 함께 제공해야 합니다.
- 기존 명시 인자 실행과 Bridge 표시 전용 모드는 이 문서의 앞 절과 동일합니다.
  물리 전원과 학교 접속은 운영자가 모형 옆에 있는 별도 검증에서 확인합니다.

### 가상 문으로 시연 검증

시연 패키지 루트에서 각 명령을 별도의 PowerShell에서 실행합니다.

~~~powershell
powershell.exe -NoProfile -File .\deploy\exhibit\Start-ElevSafe.ps1 -Virtual
powershell.exe -NoProfile -File .\deploy\exhibit\Start-Bridge.ps1
~~~

가상 모드에서는 COM이나 ESP32가 필요 없습니다. 새 시나리오를 선택하기 전에 화면의
가상 문 CLOSED를 확인하고 관리자 탭을 닫아 제어권을 해제합니다. 동일 프로필의
정상 INHIBIT 뒤에는 가상 장치만 CLOSED를 자동으로 재선언합니다. COM을 사용하는
실물 모드는 인자 없이 실행하며, 실제 CLOSED 확인과 버튼 선언을 유지합니다.
C의 위험 HOLD가 활성화된 상태에서 같은 프로필을 선택하면 기존 연결은 INHIBIT되고
새 PCR은 대기합니다. 가상 문이 CLOSED이고 관제 위험 표시와 관리자 제어권이 해제된
때에 전환하세요. 화면에 Frame N/A가 남으면 승인 로그를 확인한 뒤 기존 런처를 정상
종료하고 시험을 다시 준비합니다.
자동 관리 모드의 초기 동기화는 B의 방향만 나타나는 OPENING/CLOSING을 기다리고,
확인된 OPEN/CLOSED 끝점으로 이동합니다. 일반 문 제어와 기존 명시 인자 실행은 그대로입니다.

### Windows 가상 시연 확인

S3-7 → S4-4 → S3-7 → S4-5 → S3-7 순서로 Windows GUI에서 검증했습니다.
같은 회차는 PID를 유지하며, 다른 cfg·맵으로 갈 때는 새 INHIBIT 응답 이후 PID가
교체됩니다. 각 PCR은 승인 뒤 첫 프레임부터 송출합니다. Bridge는 새 Backend에
자동으로 재연결합니다.

검증 Windows에서는 연결 전단의 일시적 Winsock `EFAULT`가 관측됐습니다.
상태 조회, 같은 epoch 승인 갱신, 그리고 전송 전 연결 단계에서 실패한 제어 요청만
700ms 전체 기한 안에 최대 다섯 번 시도합니다. 승인과 INHIBIT 검사는
그대로 유지합니다. 계속 실패하면 Emulator 승인 상태, Backend 종료 및 포트 점유를
확인합니다.

### 팀원이 PCR과 설정을 등록하는 방법

1. ElevSafe와 jin-1031 Radar Tools 포크를 최신화합니다. 시연 런타임 변경이 반영된
   두 소스를 짝지어 사용하며, Radar Tools는 --exhibit 및 /v1 승인 프로토콜을 지원해야 합니다.
   운영 패키지에는 빌드한 두 저장소의 커밋과 바이너리 SHA-256을 함께 기록합니다.
2. PCR을 예를 들어 recordings/r05/s4-5_t04/s4-5_t04.pcr에 둡니다. 실제 녹화 회차와
   배경 맵 출처를 확인해 config/r05/elevator_5th.cfg와 대응 CSV를 배치합니다.
   cfg의 background.map_path는 cfg가 있는 폴더부터 해석합니다.
3. 각각 Get-FileHash -Algorithm SHA256 -LiteralPath <파일>로 해시를 계산합니다.
   scenario-map.json의 r05/s4-5_t04 항목을 예시로 복사합니다. ID와 각 파일의 상대 경로,
   PCR·cfg·배경 맵 SHA-256을 실제 값으로 바꿉니다. 같은 파일 이름이라도 회차별 폴더와 ID로 구분합니다.
4. cfg 선택은 프로필로 고정합니다. 현재 검증 매핑은 B의 방향 뒤집힘 필터가 포함된 최신
   공식 cfg를 사용합니다. 이전 Stage 24 실물 cfg는 해시가 다르므로 섞어 쓰지 않습니다.
   Source checkout에서는 signal_processing/config 아래 공식 cfg를 복사하고
   데이터 담당자가 제공한 회차별 CSV와 조합합니다. 기존 실물 프로필을 사용하려면
   별도 경로와 새 항목으로 등록합니다.
5. 운영 환경에서는 팀 승인 경로로 전달받은 config.local.json을 deploy/exhibit에 둡니다.
   실물의 COM 번호가 다르면 comPort를 맞춥니다. 학교 관제에서 Bridge 연결과
   관리자 제어 가능 상태를 확인한 뒤 OPEN/HOLD/CLOSE를 시험합니다.
   전환 후 연결이 돌아오지 않으면 이전 Backend가 종료됐는지, WebSocket 8080과
   Radar 29172가 다른 프로그램에 점유됐는지 확인합니다. INHIBIT가 확인되지 않으면
   다음 재생을 시작하기 전에 원인을 확인합니다. 실물은 서보 전원을 분리합니다.

### 폴더로 cfg와 배경 맵 자동 적용

기존 scenario-map.json이 있는 패키지는 고정 매핑과 사전 등록 SHA-256 검사를 계속 사용합니다.
새 폴더 방식은 맵이 없는 **별도 패키지**에서 같은 Start-ElevSafe.ps1로 자동 활성화합니다.

- PCR이 있는 폴더에서 시작해 recordings/까지 올라가며 가장 가까운 cfg를 사용합니다.
  해당 폴더의 cfg가 여러 개이거나 상위에도 cfg가 없으면 시작을 거부합니다.
- cfg의 기존 파일명을 유지할 수 있습니다. background.map_path는 패키지 내부의 상대 경로여야
  하며, 파일명 추정 없이 cfg에서 읽습니다. 외부 경로·링크·junction은 거부합니다.
- 올바른 폴더에 PCR을 복사한 뒤 런처를 다시 실행하면 기존 Emulator 전체 목록에서 선택할 수
  있습니다. 실행 중 추가한 PCR은 다음 실행부터 사용합니다. 회차별 번호 규칙은 없습니다.
- 실행 전에 PCR·cfg·배경 맵을 .runtime 아래에 복사하고 해시와 원본의 복사 중 변경 여부를
  확인합니다. 실행 중 원본을 편집해도 현재 복사본에는 반영되지 않습니다. 승인 전에 복사본의
  해시를 다시 검사합니다. cfg와 배경 맵의 해시 조합으로 Backend 재사용 여부를 결정합니다.
- 폴더 방식의 해시는 **실행 시작 시 읽은 파일의 일관성**을 확인합니다. 사전 승인된 파일과의
  비교가 필요한 공식 패키지에는 기존 고정 매핑을 사용합니다. .runtime을 직접 편집하지 마세요.
- 정상 종료 시 Backend의 INHIBIT 응답과 종료, Emulator 종료를 확인한 뒤 해당 실행의
  `.runtime/folder-*` 복사본을 지웁니다. 초기 복사나 검증에 실패해도 생성 중이던 복사본을 지웁니다.
- 강제 종료 또는 종료 확인 실패 후에는 복사본이 남을 수 있습니다. 다음 실행은 새 복사본을
  사용합니다. 이전 복사본은 해당 Backend와 Emulator가 모두 종료된 것을 확인한 뒤 정리합니다.

```text
deploy/exhibit/
  recordings/
    r03/
      elevator_3rd.cfg
      s3-7_t01/s3-7_t01.pcr
      s4-4_t01/s4-4_t01.pcr
    r05/
      elevator_5th.cfg
      s4-5_t04/s4-5_t04.pcr
    data/background/
      elevator_3rd_bg.csv
      elevator_5th_bg.csv
```

이 예시에서 cfg는 ../data/background/ 아래의 맵을 참조합니다. 다른 프로필이 필요한
하위 폴더에는 개별 cfg를 둘 수 있습니다. 표준 시작 방법과 정상 종료 순서는 동일합니다.

### 모형 문 레이더 추종 실험

승인된 관리형 시연에서만 실험 옵션을 사용할 수 있습니다. 아래 명령 중 하나를 선택합니다.

| 실행 순서 | PowerShell 명령 |
| --- | --- |
| 기존 Virtual | `.\deploy\exhibit\Start-ElevSafe.ps1 -Virtual` |
| B 추종 Virtual | `.\deploy\exhibit\Start-ElevSafe.ps1 -Virtual -MeasuredDoorFollow` |
| 기존 Serial | `.\deploy\exhibit\Start-ElevSafe.ps1` |
| B 추종 Serial | `.\deploy\exhibit\Start-ElevSafe.ps1 -MeasuredDoorFollow` |

두 Serial 모드는 config.local.json의 comPort 설정과 기존 CLOSED 선언 절차를 사용합니다.
관제 실행은 모든 모드에서 동일합니다.

- 최초 동기화는 그대로 진행합니다. 이후 연속 관측한 B의 OPEN/CLOSED만 일반 개폐 목표로
  사용하며, 전이·UNKNOWN·오래된 관측은 새 추종 명령을 만들지 않습니다.
- 실험 모드의 평상시 4초 닫힘은 사용하지 않습니다. C의 안전 HOLD/CLOSE는 그대로 동작합니다.
- 수동 움직임이 완료되고 수동 HOLD나 원격 제어권이 없을 때 새 관측으로 복귀합니다.
  버튼 해제는 물리 HOLD에만 적용됩니다. 원격 및 로컬 관제의 HOLD에는 후속 명령이 필요합니다.
- Emulator에서 승인 또는 갱신에 성공한 현재 epoch를 런처가 제한된 수명의 실행 파일로
  전달합니다. Backend가 처리 가능한 장치 세션과 신선한 Radar 관측을 다시 확인합니다.
- Serial 추종은 Exhibit 펌웨어 0x000203과 CanMeasuredFollow가 필요합니다. 0x000202는
  새 Backend의 기존 Serial 모드에서 사용할 수 있습니다. 구 Backend와 0x000203은 지원하지 않습니다.
- Backend가 재생 권한과 관측을 확인합니다. ESP32는 관리형 런처의 옵션이 켠 장치 권한과
  현재 Serial 세션을 확인합니다. 일반 AUTO OPEN과 비관리형 실행은 계속 거부합니다.

Windows Backend는 승인 파일을 원자적으로 교체할 수 있게 열고, 공유 위반(32)만 기존 lease와 Radar 신선도 기한 안에서 최대 세 번 다시 읽습니다. 로그의 `authority rejected reason=`은 판독·만료·epoch·장치 세션 오류를 구분합니다. 이동 중 차단 로그의 `ticket`, `ack`, `applied`로 해당 명령을 대조할 수 있습니다.

### 관리형 전환과 자동 닫힘

Emulator가 명시적 선택 epoch를 제공하면 같은 프로필의 새 PCR 또는 Replay에서 해당 Radar 세션의 정상 EOF 한 번을 식별합니다. 준비 대기 중에는 카드를 한 번 선택하고 실제 닫힘을 확인한 뒤 CLOSED를 선언합니다. 실제 장치 연결이 끊기거나 같은 epoch에서 준비 상태를 잃으면 런처가 종료됩니다. 이전 Emulator도 기존 재연결 예산으로 실행할 수 있습니다.

Preplay에서 새 PCR을 선택하면 첫 프레임 전까지 관제에 빈 승객 목록과 레이더 문 상태 UNKNOWN을 표시합니다. 모형 문은 장치의 현재 상태를 표시합니다.

C 안전 HOLD 동안에도 유효한 B OPEN이 세 프레임 연속 확인되면 닫힌 모형 문을 열 수 있습니다. HOLD 동안 B CLOSE는 차단하며, HOLD만으로 문을 열지는 않습니다. 관제 제어권과 수동 HOLD가 우선합니다.

B 추종 모드에서 시스템의 자동 CLOSE가 목표 도달 추정까지 완료되면, 유효한 B CLOSED가 연속 세 번 관측된 뒤 다음 OPEN을 추종합니다. 수동 명령과 C 안전 HOLD에는 기존 중재 정책이 적용됩니다.

### 가상 문을 먼저 준비한 뒤 PCR 재생하기

Windows 가상 시험에서는 다음 명령으로 실제 Radar Emulator를 실행합니다.

~~~powershell
.\Start-ElevSafe.ps1 -Virtual -MeasuredDoorFollow -Preplay
~~~

Preplay에서 사용하는 Radar Emulator 소스는 `jin-1031/sg-radar-tools`의 `d6dddcd7e7e7a2912419b10f3ba8eff462d0c29b`입니다. fork main의 병합 커밋 `397d22ea429470c690d3909d855bf77e2fe38d56`도 같은 소스 트리입니다.

실행기 옆에 UTF-8 `scene-starts.json`을 둡니다. 아래 예시의 해시와 위치는 검증할 자료에 맞게 입력합니다. 키는 Emulator가 선택한 recordings 기준 상대 경로입니다.

~~~json
{
  "r05/s4-3_t02.pcr": {
    "endpoint": "OPEN",
    "pcrSha256": "<PCR SHA-256 소문자>",
    "profile": "<cfg SHA-256 소문자>:<배경 맵 SHA-256 소문자>"
  }
}
~~~

촬영 시작 위치가 확인된 OPEN 또는 CLOSED를 등록합니다. cfg의 motion.initial 값만으로 시작 위치를 결정하면 안 됩니다. 미등록 장면이나 해시가 달라진 장면은 승인 대기 상태에 머뭅니다. 기존 경로 검사에 맞는 PCR 이름을 사용합니다.

1. Emulator 카드를 한 번 선택합니다. 가상 문이 목표 끝점에 있으면 추가 구동을 생략합니다. 이동이 필요하면 Backend가 해당 명령의 적용과 목표 도달 추정을 확인합니다.
2. 런처 콘솔에 `Virtual door aligned`가 표시되면 안내된 `OPEN+CLOSE <epoch>`를 입력하고 Enter를 누릅니다. 이것은 가상 시험의 두 버튼 입력입니다. 이때 Emulator가 해당 선택의 첫 프레임부터 송출합니다. 다른 선택의 입력은 사용할 수 없습니다.
3. 다음 카드를 선택하면 새 epoch에서 같은 단계를 반복합니다. 이전 세션 종료 시 확인한 가상 끝점과 INHIBIT 응답이 필요합니다. 이동 중단 등으로 위치를 신뢰할 수 없으면 재생 승인을 보류합니다.
4. 종료는 기존처럼 Ctrl+C를 사용합니다. 이 시험의 준비 상태는 런처 콘솔에서 확인합니다. 실물 0x000203 보드는 이 옵션을 사용할 수 없습니다.

### 실물 문을 먼저 정렬한 뒤 PCR 시작하기

실물 경로는 같은 빌드의 Backend와 Exhibit 펌웨어 `0x000204` (`CanStageStart`, `CanMeasuredFollow`)를 사용합니다. 실행기 폴더에서 다음 명령을 실행합니다.

~~~powershell
.\Start-ElevSafe.ps1 -MeasuredDoorFollow -Preplay
~~~

1. 실제 문이 완전히 닫혀 있고 관리자가 제어권을 해제한 상태에서 첫 장면을 선택합니다. Backend 연결 뒤 두 버튼을 함께 약 3초 눌렀다 놓아 최초 CLOSED를 선언합니다.
2. 런처가 등록된 PCR·cfg·배경 맵의 해시를 확인하면 재생이 대기합니다. Backend가 필요한 경우 문을 OPEN 또는 CLOSED로 이동시킵니다. `Device estimated`가 뜨면 눈으로 실제 위치를 확인하세요. 목표 도달은 PWM과 시간에 따른 추정입니다.
3. 두 버튼을 모두 놓은 상태에서 다시 OPEN·CLOSE를 함께 1초 이상 눌렀다 놓으면 그 선택의 첫 프레임부터 재생합니다. 최초 선언, 이동 중 누른 버튼, 이전 장면의 입력은 재생 승인이 될 수 없습니다.
4. 다음 장면을 선택하면 이전 재생 권한이 끝납니다. 정지한 끝점과 INHIBIT 응답이 확인된 경우 같은 보드에서 최초 INHIBIT 후 15초 이내에 그 끝점을 인계받아 다음 목표로 정렬합니다. 같은 프로필은 Backend를 유지하고, 다른 프로필은 최종 INHIBIT 확인과 COM 해제 후 교체합니다.
5. 정렬 도중 중단, 보드 재부팅·단절 또는 위치 인계 만료로 위치를 신뢰할 수 없으면 재생은 대기합니다. 이때만 실제 닫힌 위치를 확인하고 최초 선언 절차로 복구하세요. 구동 중 실제 위치가 표시와 다르면 시작 버튼을 누르지 말고 서보 어댑터를 분리하세요. 정상 종료는 Ctrl+C입니다.

실제 장면 설정은 팀 시연 폴더에서 관리합니다. B의 UNKNOWN이나 팀이 정한 시연용 시작 위치만으로 촬영 당시 위치를 확인할 수는 없습니다.
기존 독립 시연으로 복구할 때는 서보 전원을 분리한 뒤 보관한 0x000203 이미지와 같은 버전의 Backend·런처 패키지로 함께 복구하세요. 부트로더·파티션·앱 검증과 USB 단독 IDENTITY 확인은 [보드 가이드](../../firmware/boards/esp32_devkitc/README.md)를 따릅니다. 복구 후에는 `-Preplay`를 생략합니다.

촬영 시작 위치를 확인한 OPEN/CLOSED 항목만 위 JSON 형식으로 등록하세요. 실물 모드는 `purpose: "virtual test fixture"`로 표시한 가상 시험 자료를 거부합니다. OPENING/CLOSING만으로는 출발 끝점을 결정할 수 없습니다.
