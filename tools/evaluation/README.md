# PCR 오프라인 평가

PCR 1.0 녹화와 검토한 정답을 입력받아 기존 A/B/C의 프레임별 판단을 평가합니다. CLI 두 역할은 데이터·정답 관리와 제품 실행·채점입니다. 정답이 없어도 `--analysis`로 프레임을 수집할 수 있습니다. PCR 생성·수정은 이 단계의 범위 밖입니다.

## 준비

Python 3.10 이상, 명시적으로 고정한 Radar Studio의 `tools/pcr/pcr_loader.py`, ElevSafe Release 빌드가 필요합니다. Python과 설치 경로는 Windows나 WSL에서 동일한 OS 형식으로 준비합니다. Build는 저장소 루트에서 실행합니다.

Reader 파일은 Radar Fork의 `a197217e78bc113af34b1ad2141afbe33fde36ed`에 이미 있습니다. 이 Reader는 `parse_header`, `parse_payload`, PCR 1.0 헤더·Point 레이아웃을 제공하며 증강 PR 없이도 실제 PCR 평가가 가능합니다. 별도 저장소 위치는 자유롭게 선택해 `--reader <pcr_loader.py>` 또는 `ELEVSAFE_PCR_READER`로 지정합니다. 임시 가상환경은 Windows에서 `py -3 -m venv .venv`, WSL에서 `python3 -m venv .venv`로 만들 수 있습니다. 아래 `python`은 각각 `.venv\Scripts\python.exe` 또는 `.venv/bin/python`으로 실행해도 됩니다.

C++ Runner에는 CMake 3.20 이상, C++20 컴파일러와 기존 Backend 빌드 의존성이 필요합니다. 특히 CMake가 Eigen3를 찾을 수 있어야 합니다. Debian/Ubuntu의 `libeigen3-dev` 또는 Windows의 `vcpkg install eigen3:x64-windows`를 사용할 수 있습니다. vcpkg는 Configure에 `-DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake`를 추가하거나, 별도 Eigen 설치에서 `-DEigen3_DIR=<Eigen3Config.cmake가 있는 폴더>`를 지정합니다. WSL에서 `venv`가 `ensurepip` 오류로 끝나면 배포판의 `python3-venv` 패키지가 필요합니다.

```text
python -m pip install -r tools/evaluation/requirements.txt
cmake -S . -B build-eval -DELEVSAFE_BUILD_EVALUATION=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build-eval --config Release
ctest --test-dir build-eval -C Release --output-on-failure
```

러너는 single-config 빌드에서 `build-eval/tools/evaluation/pcr_evaluation_runner`에 생깁니다. Windows에서는 `.exe`를 사용하고 Visual Studio 같은 multi-config 생성기에서는 해당 경로 아래 `Release` 디렉터리에 있습니다. Windows가 만든 linked Worktree를 WSL로 빌드할 때 WSL Git이 `.git` 포인터를 해석하지 못하면 Windows에서 확인한 전체 SHA를 `-DELEVSAFE_EVALUATION_SOURCE_SHA=<40자리 SHA>`로 제공합니다. 제품 SHA는 CMake Configure의 값이며, 작업 소스와 실제 실행 파일은 리포트의 해시로 추적합니다.

## 목록과 정답 작성

```text
python -B tools/evaluation/evaluation.py inventory --data-root <PCR-directory> --reader <pcr_loader.py> --output dataset.json
python -B tools/evaluation/evaluation.py templates --manifest dataset.json --date 20261128 --output templates-1128
python -B tools/evaluation/evaluation.py import-csv --manifest dataset.json --input templates-1128/annotations.csv --output reviewed.json
python -B tools/evaluation/evaluation.py validate --manifest dataset.json --annotations reviewed.json --reader <pcr_loader.py>
```

Inventory는 PCR마다 SHA256과 내부 세션 수를 읽고, 첫 관측을 0으로 한 시각·빈 프레임·점 수·간격·평균 FPS를 기록합니다. 파일을 열 때 읽기 전용으로 접근합니다. 경로는 데이터 루트 기준입니다. 환경 설정은 자동으로 추정하지 않습니다. 별도 manifest 사본에 각 PCR의 `config`와 `background`를 `{"path": "...", "sha256": "..."}` 형식으로 지정하고, 설치·맵 대응을 확인한 경우에만 `environment_status`를 `verified`로 둡니다. 배경 없는 cfg에는 `background: null`을 사용합니다. 자산 상대 경로의 기준은 manifest 위치이며 `--asset-root`로 바꿀 수 있습니다.

같은 PCR 해시와 내부 세션 ID는 동일 레코드로 표시합니다. 이름이 같고 해시가 다른 edited PCR에는 `candidate`만 부여합니다. 원본을 확인한 경우 동일 `source_session_id`를 지정하고 관계를 `confirmed`로 기록합니다. 분할은 `development`, `validation`, `test`, `regression`, `unassigned`를 지원합니다. 동일 원본·동일 파일 세션·확인되지 않은 raw/processed 후보의 서로 다른 분할 배정을 검사합니다. 식별 가능한 피험자·환경 그룹의 분할은 데이터 담당자가 관리합니다.

### EV_ 독립 평가

`EV_` 접두사가 붙은 촬영은 고정한 알고리즘과 임계값을 평가하는 `test` 분할입니다. 목록 생성과 검증은 파일명 외에 PCR SHA256·내부 세션 ID, `source_session_id`, raw/processed 후보, 증강 부모 계보를 따라 해당 분할을 유지합니다. 기존 목록의 `unassigned` EV_ 행은 읽을 때 `test`로 해석합니다. 다른 분할로 배정한 행은 오류로 표시합니다. 가공 후보와 확인할 수 없는 증강 계보는 `lineage_review: true`로 표시합니다.

별도 목록이나 이름을 바꾼 복사본을 사용할 때는 원본·가공·증강의 관계를 담은 **신뢰한 전체 목록**을 `--reference-manifest`로 함께 지정합니다. 증강 도구에 원본 `--parent-manifest`를 넘겨 원본 분할과 계보가 파생 목록에 남도록 합니다. 이름과 내용이 모두 바뀌었고 계보도 누락된 파일의 출처는 이 도구에서 알아낼 수 없습니다. 전체 목록과 검토 기록을 보존하고, 독립 평가 결과를 튜닝 입력으로 다시 사용하지 않습니다.

검토자는 CSV의 `sources`, `review_status`, `evaluable`을 작성합니다. `expected_types`와 `forbidden_types`에는 `FALL|IMMOBILE`처럼 구분자를 사용할 수 있습니다. 사건 수준의 `expected_json`과 `negative_windows_json`은 스키마의 배열을 그대로 입력합니다. CSV는 템플릿 작성용이며 리뷰된 다중 인물 대응이나 자세한 공간·제어 조건은 JSON에서 편집합니다. 영상/PCR 동기점이나 독립 관측 출처가 없는 템플릿은 `unreviewed`로 남습니다. 출처와 승인 상태를 적어도 품질을 자동 인증하지는 않으므로 팀 검토가 필요합니다.

`annotation.schema.json`은 데이터 참조와 cfg·맵 해시, 사건·부정 범위, 시간 불확실성, 인물 대응, 선택적 공간·문 명령 및 증강 계보를 관리합니다. `start_us`·`end_us`는 첫 관측 기준입니다. 사건 수준에는 최대 허용 지연과 동기 불확실성을 명시합니다. 증강 평가에는 원본 PCR 해시·세션 및 정답, 변형 순서와 파라미터·Seed·도구 버전, 출력 해시, 프레임/시간 대응, 정답 보존과 검토 상태가 필요합니다.

## 실행과 결과

```text
python -B tools/evaluation/evaluation.py run --manifest dataset.json --annotations reviewed.json --reader <pcr_loader.py> --runner <Release-runner> --output run-01
python -B tools/evaluation/evaluation.py run --manifest <bundle>/dataset-manifest.json --annotations <bundle>/annotations.json --reference-manifest dataset.json --reader <pcr_loader.py> --runner <Release-runner> --cohort augmented --analysis --output augmented-run-01
python -B tools/evaluation/evaluation.py run --manifest dataset.json --pcr 20261113/raw/s3-7_t01.pcr --session 0 --analysis --reader <pcr_loader.py> --runner <Release-runner> --output probe-01
python -B tools/evaluation/evaluation.py report --run run-01 --output rerender-01
```

`--cohort real|augmented|all`, `--date`, 반복할 수 있는 `--scenario`를 지원합니다. 지정한 cfg·맵이 없거나 해시가 달라졌으면 `RUN_ERROR`로 기록합니다. 담당자가 환경 설정을 확인하지 않은 데이터는 정식 채점에서 `NOT_EVALUABLE`입니다. 출력 디렉터리는 새 이름을 사용합니다. 종료 코드 0이면 실행·리포트 작성이 완료됐고, FAIL 시험이 있어도 결과를 읽을 수 있습니다. 종료 코드 1은 실행 오류 또는 목록 오류, 2는 명령·명세 오류입니다.

```text
python -B tools/evaluation/evaluation.py run --manifest dataset.json --purpose tuning --split development --reader <pcr_loader.py> --runner <Release-runner> --output tuning-dev
python -B tools/evaluation/evaluation.py run --manifest dataset.json --purpose tuning --split validation --reader <pcr_loader.py> --runner <Release-runner> --output tuning-validation
python -B tools/evaluation/evaluation.py run --manifest dataset.json --annotations reviewed.json --purpose final --split test --reader <pcr_loader.py> --runner <Release-runner> --output holdout-final
```

기존 `run` 호출은 비-test 평가로 동작합니다. 계보가 미확인인 가공·증강 데이터는 일반 평가와 분석에서도 제외됩니다. 별도 목록의 가공·증강 데이터를 사용하려면 원본까지 연결하는 `--reference-manifest`를 전달합니다. `--purpose tuning`은 `development`와 `validation`만 사용하고 `unassigned`는 제외합니다. 분할이나 계보 정책에 걸리는 입력을 개별 선택하면 이유와 함께 실패합니다. `--purpose regression`은 `regression` 전용입니다. 독립 평가는 `--purpose final --split test`를 함께 지정합니다. `--cohort all`이나 `--analysis`에서도 같은 분할 정책이 적용됩니다. 실행 메타데이터에 목적, 요청 및 포함 분할, 선택·처리 건수를 기록하고, 보고서는 분할별 실제·증강 결과를 따로 집계합니다.

Reader → 길이·해시 검사 → 세션별 바이너리 입력 → `RadarFrame` → `toSignalFrame()` → `SignalPipeline::process()` → `TrackingDemo::observe()`가 실제 경로입니다. 세션마다 프로세스를 새로 시작하며 빈 프레임도 호출합니다. 원시 첫 `delta_us`는 보존하고 관측은 0부터 시작합니다. 내부 세션 wire v1은 little-endian의 반복 `uint32 frameCount, uint64 deltaUs, uint32 pointCount, pointCount × (5 float32, int32 targetId)`입니다. 이 wire는 도구 내부에서만 사용합니다.

- `frame-results.jsonl`은 실행·PCR·세션 ID, 프레임 시각·점 수·B 클러스터 및 문 상태·C 공개 트랙·안전·문 요청·처리시간·오류를 기록합니다. `processing_us`는 A 입력 변환부터 C 완료까지의 호스트 단조 시간입니다. TCP 수신·재생·WS 시각은 이 오프라인 경로에서 수집되지 않습니다.
- `detected-events.json`에는 이미 존재하는 CONFIRMED 안전 상태의 사건을 기록합니다. 연속된 동일 상태는 한 사건입니다. LOST나 미관측 공백을 회복으로 처리하지 않으며, 같은 공개 ID의 같은 경보가 돌아오면 관측 구간만 추가합니다. 실제 NORMAL 전환이 관측되고 공백이 없을 때 지속·회복 시간을 산출합니다. FALL에서 IMMOBILE로 전환하면 두 사건을 각각 기록합니다.
- `scenario-results.csv/.json`, `evaluation-summary.json`, `run-metadata.json`, `evaluation-report.html`에 공통 결과를 기록합니다. HTML은 외부 자원 없이 Windows Chrome에서 파일로 직접 열 수 있습니다.
- Scenario-level은 유형별 존재 여부를 계산합니다. Event-level은 시간 창과 검토된 인물 대응으로 최대 개수 일대일 매칭을 수행합니다. 단일 인물 정답도 실제 출력에서 공개 트랙이 복수라면 인물 대응을 따로 검토해야 합니다. 관측되기 전에 녹화가 끝난 허용 창은 미평가 사유로 기록합니다. FP는 검토된 부정 범위에서만 세고, 부정 근거가 불충분하거나 분모가 0이면 Precision·F1은 미산출로 둡니다.
- Real-only는 원본 그룹당 대표 입력 하나를 사용하며 raw 우선입니다. 확인되지 않은 편집본은 진단 그룹으로 나타납니다. Augmented-only는 PCR 해시·세션·cfg/맵 해시가 같은 실행을 중복 제거합니다. 동일 PCR의 설정 민감도 사례도 다른 cfg라면 보존합니다. 원본별 및 유형별 결과와 함께, 합성까지 포함한 Combined를 표시합니다. 시나리오 성패와 이벤트 정확도는 서로 다른 분모로 계산합니다.
- 오프라인 C 문 명령은 요청입니다. A 적용·Dashboard 표시·물리 문 성공률에는 별도 TCP 통합 시험과 평가 정답이 필요합니다. A–D 문서의 안전 OPEN 설명과 C의 CLOSED 분기 행동 차이는 팀에서 먼저 정리해야 합니다. Phase/위치/점유 정확도 및 Tracking Loss의 상세 채점은 독립 정답이 확보된 뒤 추가할 수 있습니다.

자동 평가 도입으로 기존 Windows Chrome + 독립 Backend + Radar Emulator GUI 실행 방식은 바뀌지 않습니다. TCP 통합 확인은 기존 실행기로 PCR을 선택하고 시작 지점 및 FPS를 기록합니다. 이때 Emulator의 고정 FPS와 프레임 번호 재인코딩 때문에 원본 관측 시간을 사용하는 오프라인 결과와 출력 시각이 다를 수 있습니다.

### 정답 작성과 증강 검토

1. `inventory` 후 실제 설치에 대응하는 cfg·맵 및 해시를 입력합니다. Windows에서는 `Get-FileHash -Algorithm SHA256`, WSL에서는 `sha256sum`을 사용합니다. 상대 데이터 루트는 manifest 파일 기준, 자산은 manifest 폴더 또는 `--asset-root` 기준입니다.
2. 11월 28일 자료는 `templates --date 20261128`로 미검토 양식을 만들 수 있습니다. 차기 촬영에는 `--date` 없이 새 목록에 대해 양식을 생성합니다. 시나리오 수준에서 독립 영상으로 확인한 사건 존재만 `expected_types`에 기록합니다.
3. 사건 수준에서는 같은 사람에 같은 `person_id`를 부여합니다. 영상·PCR 동기점(예를 들어 독립 기록의 공통 시작 신호)을 기록한 뒤 최초 PCR 관측을 0으로 하여 사건의 시작·종료, 최대 검출 지연, 동기 불확실성을 마이크로초로 기입합니다. 멀티 인물 대응이 필요하면 CSV 변환 후 JSON에서 심사한 ID 대응을 추가합니다.
4. 독립 관측으로 사건 부재를 확인한 시간 창만 `negative_windows_json`에 기록합니다. 미확정 범위는 `unreviewed`와 `evaluable:false` 상태를 유지합니다. `import-csv` 후 `validate`를 수행하고 HTML에서 RUN_ERROR, NOT_EVALUABLE, 채점된 결과를 확인합니다.
5. Radar 증강 번들의 PCR·계보 해시를 먼저 `verify`로 확인합니다. 파생 정답의 시간 창과 사람·구역·문턱 의미를 재검토하고, 검토 전에는 위의 `--analysis`를 사용합니다. 원본과 동일한 `source_session_id`와 분할을 유지합니다. 회귀 측정과 독립 test의 결과는 별도 실행으로 관리합니다.

Reader 오류가 나면 PCR 1.0 파일인지, 명시한 모듈·Python 의존성이 같은 OS에서 접근 가능한지 확인하세요. `RUN_ERROR`라면 cfg·맵 해시, 실제 맵 활성화, C++ Runner와 Release 빌드를 확인하세요. 압축·비압축 입력 상한은 각각 약 512 MiB입니다. PCR과 세션을 메모리에 펼치므로 Python 객체를 포함한 최고 메모리 사용량은 이보다 클 수 있습니다.

## 테스트

```text
python -B -m unittest discover -s tools/evaluation/tests -v
```

리더·Runner 통합까지 실행하려면 `ELEVSAFE_PCR_READER`와 `ELEVSAFE_EVALUATION_RUNNER` 환경 변수에 실제 경로를 설정합니다. 시나리오 및 사건 테스트에는 합성 fixture와 손으로 쓴 정답만 사용합니다.
