import React, { useState, useEffect, useRef } from 'react';
import './App.css';

// 🛠️ [실제 도면 규격 설정 - 단위: cm]

const WAITING_COMPRESSION = 0.5; // 승강장 화면 왜곡 비율 (0.5 = 50% 길이로 축소. 원하면 조절하세요)

// 이제 px 단위로 머리 아프게 고민할 필요 없이 실제 줄자로 잰 cm 길이를 넣으세요!
const CONFIG_CM = {
  ELEV_WIDTH: 162,      // 카 폭 (가로)
  ELEV_DEPTH: 137,      // 카 깊이 (세로)
  DOOR_WIDTH: 88,       // 출입구 폭
  DOOR_THICKNESS:24,    // 문틈 두께 (세로 폭)
  WAITING_DEPTH: 250 * WAITING_COMPRESSION,   // 승강장(대기 구역) 길이
  WAITING_WIDTH: 166,   // 승강장 최대 폭
  TRAP_DEPTH: 52 * WAITING_COMPRESSION,       // 사다리꼴 깊이
  TRAP_BOTTOM_W: 101,   // 사다리꼴 하단 폭
};

// 🔍 화면 확대/축소 비율 (1cm = 몇 px로 그릴 것인가?)
// 도면이 화면에 비해 너무 작으면 이 숫자를 2.5, 3.0으로 늘리고, 너무 크면 1.5 등으로 줄이세요.
const SCALE = 1.6;


/* [실제 연동 시 바꿀 설정]
 * false: 예시 승객과 문 애니메이션으로 UI 테스트 (서버 연결 안 함)
 * true : WebSocket으로 데이터 수신 및 명령 전송
 */
const USE_REAL_WEBSOCKET = true;
// 개발(npm start)일 때는 지금처럼 127.0.0.1, 빌드해서 서버에 올리면 "페이지를 연 주소/radar"
const RADAR_WS_URL = process.env.REACT_APP_WS_URL
  || (process.env.NODE_ENV === 'production'
    ? `${window.location.protocol === 'https:' ? 'wss' : 'ws'}://${window.location.host}/radar`
    : 'ws://127.0.0.1:8080/radar');
    
const MAX_WIDTH = Math.max(CONFIG_CM.ELEV_WIDTH, CONFIG_CM.WAITING_WIDTH);
// 외곽선을 한 번 계산합니다. 내부 구분선과 면 채우기는 없습니다.
const PLAN = (() => {
  const c = MAX_WIDTH / 2;
  const cabinL = c - CONFIG_CM.ELEV_WIDTH / 2;
  const cabinR = c + CONFIG_CM.ELEV_WIDTH / 2;
  const doorL = c - CONFIG_CM.DOOR_WIDTH / 2;
  const doorR = c + CONFIG_CM.DOOR_WIDTH / 2;
  const trapL = c - CONFIG_CM.TRAP_BOTTOM_W / 2;
  const trapR = c + CONFIG_CM.TRAP_BOTTOM_W / 2;
  const waitL = c - CONFIG_CM.WAITING_WIDTH / 2;
  const waitR = c + CONFIG_CM.WAITING_WIDTH / 2;
  const cabinBottom = CONFIG_CM.ELEV_DEPTH;
  const doorBottom = cabinBottom + CONFIG_CM.DOOR_THICKNESS;
  const waitingTop = doorBottom + CONFIG_CM.TRAP_DEPTH;
  const height = waitingTop + CONFIG_CM.WAITING_DEPTH;

  return {
    height,
    waitingTop,
    path: `M ${cabinL} 0 H ${cabinR} V ${cabinBottom}
      H ${doorR} V ${doorBottom} L ${trapR} ${waitingTop}
      H ${waitR} V ${height} H ${waitL} V ${waitingTop}
      H ${trapL} L ${doorL} ${doorBottom} V ${cabinBottom}
      H ${cabinL} Z`,
  };
})();

// 도면, 구역 이름, 문 애니메이션을 담당합니다. children에는 승객 점이 들어갑니다.
function FloorPlan({ doorState, children }) {
  // 한쪽 문짝 최대 이동 거리 (출입구 전체 폭 88cm의 절반 = 44cm)
  const HALF_DOOR_CM = CONFIG_CM.DOOR_WIDTH / 2;
  const OPEN_SPEED = HALF_DOOR_CM / 2.68;   // 약 16.42 cm/s
  const CLOSE_SPEED = HALF_DOOR_CM / 2.35;  // 약 18.72 cm/s

  // 문 위치가 0cm(완전 닫힘) ~ 44cm(완전 열림) 범위를 벗어나지 않도록 제한
  const clampCm = (cm) => Math.min(HALF_DOOR_CM, Math.max(0, cm));

  const doorAnimRef = useRef({
    startCm: 0,       // 상태 변경 시점의 문 열림 거리 (0 ~ 44cm)
    targetCm: 0,      // 목표 문 열림 거리 (0 또는 44cm)
    startTime: 0,     // 상태 변경 시각 (ms)
    duration: 0,      // 목표까지 걸리는 시간 (s)
    speed: 0,         // 이동 속도 (cm/s, +열림 / -닫힘 / 0정지)
    lastState: 'UNKNOWN',
  });

  if (doorAnimRef.current.lastState !== doorState) {
    const now = performance.now();
    const prev = doorAnimRef.current;

    // 1. 경과 시간 × 속도로 현재 문 위치(cm) 계산 후 [0, 44cm] 범위로 고정
    const elapsedSec = (now - prev.startTime) / 1000;
    const currentCm = prev.speed !== 0
      ? clampCm(prev.startCm + prev.speed * elapsedSec)
      : prev.targetCm;

    // 2. 새 상태에 따른 목표 위치, 속도, 남은 이동 시간 계산
    let targetCm = currentCm;
    let speed = 0;
    let duration = 0;

    if (doorState === 'OPENING') {
      targetCm = HALF_DOOR_CM;
      const remainingCm = Math.max(0, HALF_DOOR_CM - currentCm);
      speed = remainingCm > 0 ? OPEN_SPEED : 0;
      duration = remainingCm / OPEN_SPEED;
    } else if (doorState === 'CLOSING') {
      targetCm = 0;
      const remainingCm = Math.max(0, currentCm);
      speed = remainingCm > 0 ? -CLOSE_SPEED : 0;
      duration = remainingCm / CLOSE_SPEED;
    } else if (doorState === 'OPEN') {
      targetCm = HALF_DOOR_CM; // 덜 열렸어도 백엔드 OPEN 확정 시 즉시 완전 열림 동기화
    } else {
      // CLOSED 또는 UNKNOWN
      targetCm = 0;            // 덜 닫혔어도 백엔드 CLOSED 확정 시 즉시 완전 닫힘 동기화
    }

    doorAnimRef.current = {
      startCm: currentCm,
      targetCm,
      startTime: now,
      duration,
      speed,
      lastState: doorState,
    };
  }

  const { duration, targetCm } = doorAnimRef.current;
  // OPEN / CLOSED / UNKNOWN 확정 시에는 애니메이션 없이 즉시 목표 위치로 고정
  const isMoving = doorState === 'OPENING' || doorState === 'CLOSING';
  const inlineTransition = isMoving && duration > 0
    ? `transform ${duration.toFixed(3)}s linear`
    : 'none';

  // 열림 비율(0 ~ 1): 0이면 완전 닫힘, 1이면 완전 열림
  const openRatio = targetCm / HALF_DOOR_CM;
  const isDoorOpen = doorState === 'OPEN' || doorState === 'OPENING';

  return (
    <div
      className="floor-plan"
      style={{ width: MAX_WIDTH * SCALE, height: PLAN.height * SCALE }}
    >
      {/* 기존 하늘색 외곽선 */}
      <svg
        className="floor-outline"
        viewBox={`0 0 ${MAX_WIDTH} ${PLAN.height}`}
        role="img"
        aria-label="캐빈과 출입구, 사다리꼴 연결부, 승강장 평면도"
      >
        <path d={PLAN.path} />
      </svg>

      {/* 공간 이름은 승객 클릭을 방해하지 않도록 CSS에서 pointer-events를 끕니다. */}
      <span className="plan-label" style={{ top: CONFIG_CM.ELEV_DEPTH * SCALE / 2 }}>
        캐빈 내부 (Cabin)
      </span>
      <span
        className="plan-label"
        style={{ top: (PLAN.waitingTop + CONFIG_CM.WAITING_DEPTH / 2) * SCALE }}
      >
        승강장 (Waiting Area)
      </span>

      {/* 실제 문 영역: 문 상태에 따라 양쪽 문짝을 수축/복원합니다. */}
      <div
        className={`plan-door-frame ${isDoorOpen ? 'is-open' : ''}`}
        style={{
          left: (MAX_WIDTH - CONFIG_CM.DOOR_WIDTH) * SCALE / 2,
          top: CONFIG_CM.ELEV_DEPTH * SCALE,
          width: CONFIG_CM.DOOR_WIDTH * SCALE,
          height: CONFIG_CM.DOOR_THICKNESS * SCALE,
        }}
      >
        <div
          className="plan-door plan-door-left"
          style={{
            transition: inlineTransition,
            transform: `translateX(-${openRatio * 100}%)`,
          }}
        >
          {doorState === 'UNKNOWN' && '문 상태'}
        </div>
        <div
          className="plan-door plan-door-right"
          style={{
            transition: inlineTransition,
            transform: `translateX(${openRatio * 100}%)`,
          }}
        >
          {doorState === 'UNKNOWN' && '확인 중'}
        </div>
      </div>
      {children}
    </div>
  );
}


function App() {
  const [doorState, setDoorState] = useState('UNKNOWN');
  const [measuredDoorState, setMeasuredDoorState] = useState(null);
  const [doorCommand, setDoorCommand] = useState(null);
  const [selectedDot, setSelectedDot] = useState(null); // 클릭한 승객 말풍선 띄우기용
  // 실제 연동에서는 빈 배열로 시작하고 서버 데이터로 채웁니다.
  // 테스트용 x, y도 m 단위이며, 문 중앙 기준 좌표입니다.
  const [passengers, setPassengers] = useState([]);

  // timestamp_us를 저장할 상태 변수 추가
  const [timestampUs, setTimestampUs] = useState(null);

  const [systemLogs, setSystemLogs] = useState([
    USE_REAL_WEBSOCKET
      ? '[WebSocket] 서버 연결 대기 중...'
      : '[테스트 모드] 실제 데이터 연동 전 UI 테스트 상태입니다.'
  ]);
  const wsRef = useRef(null);
  const doorTimerRef = useRef(null);
  
  // 10Hz 수신 렌더링 최적화 및 재접속 딜레이용 (새로 추가)
  const animationFrameId = useRef(null);
  const latestDataRef = useRef(null);
  const reconnectDelay = useRef(1000); // 시작 딜레이 1초

  const lastReceivedAtRef = useRef(null);
  const isDataLostRef = useRef(false);
  const [isDataLost, setIsDataLost] = useState(false);
  const monitorStartRef = useRef(Date.now());
  const lastTimestampUsRef = useRef(null);
  const lastTimestampUsChangedAtRef = useRef(null);
  const isRadarStaleRef = useRef(false);
  const [isRadarStale, setIsRadarStale] = useState(false);

  // 10Hz 데이터 수신 시 로그 폭발 방지를 위해 최대 50개 유지
  const log = message => setSystemLogs(prev => {
    const newLogs = [...prev, message];
    return newLogs.length > 50 ? newLogs.slice(newLogs.length - 50) : newLogs;
  });
 
  // 1. 프레임 렌더링 시점에 최신 데이터만 꺼내서 한 번에 상태 업데이트 (Throttling 분리)
  const updateStateFromLatestData = () => {
    const data = latestDataRef.current;
    if (!data) {
      animationFrameId.current = null;
      return;
    }

    if (typeof data.timestamp_us === 'number') {
      setTimestampUs(data.timestamp_us);

      const now = Date.now();
      if (lastTimestampUsRef.current === null || data.timestamp_us !== lastTimestampUsRef.current) {
        const isReset = lastTimestampUsRef.current !== null && data.timestamp_us < lastTimestampUsRef.current;
        lastTimestampUsRef.current = data.timestamp_us;
        lastTimestampUsChangedAtRef.current = now;

        if (isRadarStaleRef.current) {
          isRadarStaleRef.current = false;
          setIsRadarStale(false);
          log(`[${new Date().toLocaleTimeString()}] ✅ 레이더(timestamp_us) 갱신 재개${isReset ? ' (초기화 감지)' : ''}`);
        } else if (isReset) {
          log(`[${new Date().toLocaleTimeString()}] 🔄 레이더 timestamp_us 초기화 감지 (${data.timestamp_us}µs)`);
        }
      } else if (lastTimestampUsChangedAtRef.current === null) {
        lastTimestampUsChangedAtRef.current = now;
      }
    }

    if (['UNKNOWN', 'OPEN', 'CLOSED', 'OPENING', 'CLOSING'].includes(data.door_state)) {
      setDoorState(data.door_state);
    }

    if (!('measured_door_state' in data) || data.measured_door_state === undefined) {
      setMeasuredDoorState(null);
    } else if (['UNKNOWN', 'OPEN', 'CLOSED', 'OPENING', 'CLOSING'].includes(data.measured_door_state)) {
      setMeasuredDoorState(data.measured_door_state);
    }

    if (Array.isArray(data.passengers)) {
      setPassengers(
        data.passengers.filter(p => p && (typeof p.id === 'number' || typeof p.id === 'string') && Number.isFinite(p.x) && Number.isFinite(p.y))
      );
    }

    if ([null, 'OPEN', 'HOLD', 'CLOSE'].includes(data.door_command)) {
      setDoorCommand(data.door_command);
    }
    animationFrameId.current = null;
  };

  // 2. 웹소켓 수신 시 상태를 즉시 바꾸지 않고 최신 데이터를 임시 저장만 한 뒤 렌더링 예약
  const receiveMessage = message => {
    try {
      const data = JSON.parse(message);

      if (!data || typeof data !== 'object' || Array.isArray(data)) {
        throw new Error('JSON 객체가 필요합니다.');
      }

      const validDoorStates = ['UNKNOWN', 'OPEN', 'CLOSED', 'OPENING', 'CLOSING'];
      const validDoorCommands = [null, 'OPEN', 'HOLD', 'CLOSE'];
      const validPassengerStates = ['OUTSIDE', 'ENTERING', 'INSIDE', 'EXITING'];
      const validSafetyStates = [null, 'FALL', 'IMMOBILE'];

      const isNonEmptyString = (val) => typeof val === 'string' && val.trim().length > 0;

      const hasValidMeasuredDoorState =
        !('measured_door_state' in data) ||
        data.measured_door_state === undefined ||
        (isNonEmptyString(data.measured_door_state) &&
          validDoorStates.includes(data.measured_door_state));

      const hasValidTimestamp =
        'timestamp' in data &&
        isNonEmptyString(data.timestamp) &&
        'timestamp_us' in data &&
        typeof data.timestamp_us === 'number' &&
        Number.isInteger(data.timestamp_us);

      const hasValidDoorCommand =
        'door_command' in data &&
        (data.door_command === null ||
          (isNonEmptyString(data.door_command) && validDoorCommands.includes(data.door_command)));

      const hasValidTopFields =
        hasValidTimestamp &&
        Array.isArray(data.passengers) &&
        isNonEmptyString(data.door_state) &&
        validDoorStates.includes(data.door_state) &&
        hasValidDoorCommand &&
        hasValidMeasuredDoorState;

      if (!hasValidTopFields) {
        throw new Error('필수 최상위 Snapshot 필드가 누락되었거나 형식이 올바르지 않습니다.');
      }

      const hasValidPassengers = data.passengers.every(p => {
        if (!p || typeof p !== 'object' || Array.isArray(p)) return false;

        const hasValidId =
          'id' in p &&
          ((typeof p.id === 'number' && Number.isFinite(p.id)) || isNonEmptyString(p.id));

        const hasValidCoords =
          'x' in p &&
          typeof p.x === 'number' &&
          Number.isFinite(p.x) &&
          'y' in p &&
          typeof p.y === 'number' &&
          Number.isFinite(p.y);

        const hasValidState =
          'state' in p &&
          isNonEmptyString(p.state) &&
          validPassengerStates.includes(p.state);

        const hasValidSafetyState =
          'safety_state' in p &&
          (p.safety_state === null ||
            (isNonEmptyString(p.safety_state) && validSafetyStates.includes(p.safety_state)));

        // 선택적 label: 없거나 undefined면 통과, 있으면 string이어야 함
        const hasValidLabel =
          !('label' in p) || p.label === undefined || typeof p.label === 'string';

        // lost와 display_alpha는 둘 다 없거나(정상), 둘 다 존재해야 함 (lost === true, 0 <= display_alpha <= 1)
        const hasLostField = 'lost' in p && p.lost !== undefined;
        const hasAlphaField = 'display_alpha' in p && p.display_alpha !== undefined;

        const hasValidLostState =
          (!hasLostField && !hasAlphaField) ||
          (hasLostField &&
            hasAlphaField &&
            p.lost === true &&
            typeof p.display_alpha === 'number' &&
            Number.isFinite(p.display_alpha) &&
            p.display_alpha >= 0 &&
            p.display_alpha <= 1);

        return (
          hasValidId &&
          hasValidCoords &&
          hasValidState &&
          hasValidSafetyState &&
          hasValidLabel &&
          hasValidLostState
        );
      });

      if (!hasValidPassengers) {
        throw new Error('passengers 항목의 필수 필드가 누락되었거나 형식이 올바르지 않습니다.');
      }

      lastReceivedAtRef.current = Date.now();
      if (isDataLostRef.current) {
        isDataLostRef.current = false;
        setIsDataLost(false);
        log(`[${new Date().toLocaleTimeString()}] ✅ 유효 데이터 수신 재개`);
      }

      latestDataRef.current = data;

      // 만약 다음 프레임 예약이 안 되어 있다면 예약
      if (!animationFrameId.current) {
        animationFrameId.current = requestAnimationFrame(updateStateFromLatestData);
      }
    } catch (error) {
      console.error('수신 데이터 처리 오류:', error);
      log(`[${new Date().toLocaleTimeString()}] ⚠️ 잘못된 데이터 수신 (무시됨)`);
    }
  };

  useEffect(() => {
    let reconnectTimeout;
    let isUnmounted = false;

    const connectWebSocket = () => {
      if (!USE_REAL_WEBSOCKET || isUnmounted) return;

      const ws = new WebSocket(RADAR_WS_URL);
      wsRef.current = ws;

      ws.onopen = () => {
        log('[WebSocket] 서버 연결 완료 (10Hz 데이터 수신 준비)');
        reconnectDelay.current = 1000; // 성공 시 딜레이 초기화 추가
        if (animationFrameId.current) {
          cancelAnimationFrame(animationFrameId.current);
          animationFrameId.current = null;
        }
        latestDataRef.current = null;
        lastReceivedAtRef.current = null;
        monitorStartRef.current = Date.now();
        lastTimestampUsRef.current = null;
        lastTimestampUsChangedAtRef.current = null;
        isRadarStaleRef.current = false;
        setIsRadarStale(false);
        isDataLostRef.current = false;
        setIsDataLost(false);
        setDoorState('UNKNOWN');
        setMeasuredDoorState(null);
        setDoorCommand(null);
        setPassengers([]);
        setTimestampUs(null);
        setSelectedDot(null);
      };

      ws.onmessage = event => receiveMessage(event.data);
      
      ws.onerror = () => {
        log('[WebSocket] 연결 오류 발생');
        ws.close();
      };

      ws.onclose = () => {
        if (!isUnmounted) {
          const delay = reconnectDelay.current;
          log(`[WebSocket] 연결 종료. ${delay / 1000}초 뒤 재접속 시도...`);
          
          reconnectTimeout = setTimeout(connectWebSocket, delay);
          // 다음 번 실패 시 대기 시간 2배로 증가 (최대 10초까지만)
          reconnectDelay.current = Math.min(delay * 2, 10000); 
        }
      };
    };


    // 서버가 없을 때: 시험용 JSON을 직접 넣습니다.
    if (USE_REAL_WEBSOCKET) {
      connectWebSocket();
    } else {
      const sampleData = {
        timestamp: "2026-11-01T10:30:00Z",
        timestamp_us: 9382050,
        door_state: 'CLOSED',
        measured_door_state: 'OPEN',
        door_command: 'CLOSE',
        passengers: [
          {
            id: 1,
            x: 0.0,
            y: 1.0,
            state: 'INSIDE',
            safety_state: null,
            label: 'Passenger #1'
          },
          {
            id: 2,
            x: 0.0,
            y: 0.0,
            state: 'ENTERING',
            safety_state: 'IMMOBILE',
            label: 'Passenger #2'
          },
          {
            id: 3,
            x: 0.0,
            y: -1.0,
            state: 'OUTSIDE',
            safety_state: null,
            label: 'Passenger #3'
          },
          {
            id: 4,
            x: 0.0,
            y: -2.0,
            state: 'OUTSIDE',
            safety_state: null,
            label: 'Passenger #4'
          },
          {
            id: 5,
            x: 0.0,
            y: -3.0,
            state: 'OUTSIDE',
            safety_state: null,
            label: 'Passenger #5',
            lost: true, // ✨ 점선 테두리
            display_alpha: 0.5
          }
        ]
      };

      receiveMessage(JSON.stringify(sampleData));
      log('[테스트] 샘플 JSON을 화면에 적용했습니다.');
    }

    return () => {
      isUnmounted = true;
      clearTimeout(reconnectTimeout);
      if (wsRef.current) wsRef.current.close();
      // 종료 시 진행 중인 렌더링 프레임 취소 추가
      if (animationFrameId.current) {
        cancelAnimationFrame(animationFrameId.current);
        animationFrameId.current=null;
      }
    };
  }, []);

  useEffect(() => () => {
    clearTimeout(doorTimerRef.current);
  }, []);

  useEffect(() => {
    if (!USE_REAL_WEBSOCKET) return;

    const interval = setInterval(() => {
      const referenceTime = lastReceivedAtRef.current ?? monitorStartRef.current;
      const elapsed = Date.now() - referenceTime;

      if (elapsed >= 3000 && !isDataLostRef.current) {
        isDataLostRef.current = true;
        setIsDataLost(true);
        const reason = lastReceivedAtRef.current === null
          ? '초기 데이터 미수신 (3초 경과)'
          : '3초간 수신 없음';
        log(`[${new Date().toLocaleTimeString()}] ⚠️ 데이터 끊김 (${reason})`);
      }
    }, 500);

    return () => clearInterval(interval);
  }, []);

  useEffect(() => {
    if (!USE_REAL_WEBSOCKET) return;

    const interval = setInterval(() => {
      if (isDataLostRef.current) return;

      const refTime = lastTimestampUsChangedAtRef.current ?? monitorStartRef.current;
      if (Date.now() - refTime >= 3000 && !isRadarStaleRef.current) {
        isRadarStaleRef.current = true;
        setIsRadarStale(true);
        log(`[${new Date().toLocaleTimeString()}] ⚠️ 레이더 데이터 오래됨 (3초간 timestamp_us 미증가)`);
      }
    }, 500);

    return () => clearInterval(interval);
  }, []);

  const getTheme = (safetyState) => {
    if (safetyState === 'FALL' || safetyState === 'IMMOBILE') return 'danger';
    return 'normal';
  };

  const activePassengerCount = passengers.filter(p => !p.lost).length;

  const isDangerActive = passengers.some(
    p => p.safety_state === 'IMMOBILE' && p.state !== 'OUTSIDE'
  );

  useEffect(() => {
    if (isDangerActive) {
      const audio = new Audio('/alert-sound.mp3');
      audio.play().catch(e => console.log("브라우저 자동재생 정책 제한"));
    }
  }, [isDangerActive]);

  const getStatusLabel = (state, safetyState) => {
    if (safetyState === 'FALL') return '🚨 비상 (낙상 감지!)';
    if (safetyState === 'IMMOBILE') return '🚨 비상 (장기 미동 감지!)';
    switch (state) {
      case 'OUTSIDE': return '🧍 대기 중 (승강장)';
      case 'ENTERING': return '🚶 입장 중 (정상)';
      case 'INSIDE': return '✅ 정상 탑승';
      case 'EXITING': return '🚶 퇴장 중 (정상)';
      default: return '알 수 없음';
    }
  };

  const handleDoorCommand = command => {
    const timeStr = new Date().toLocaleTimeString();

    if (USE_REAL_WEBSOCKET) {
      const ws = wsRef.current;
      if (!ws || ws.readyState !== WebSocket.OPEN) {
        log(`[${timeStr}] 연결되지 않아 명령을 전송하지 못했습니다.`);
        return;
      }
      try {
        ws.send(JSON.stringify({ door_command: command }));
        setDoorCommand(command);
        log(`[${timeStr}] 📤 명령 송신: ${command}`);
      } catch (error) {
        console.error('명령 전송 오류:', error);
        log(`[${timeStr}] 명령 전송 실패`);
      }
      return;
    }

    // [테스트 전용]
    clearTimeout(doorTimerRef.current);
    setDoorCommand(command);
    log(`[${timeStr}] 테스트 명령: ${command}`);

    if (command === 'HOLD') {
      setDoorState('OPEN');
    } else {
      const opening = command === 'OPEN';
      setDoorState(opening ? 'OPENING' : 'CLOSING');

      const testDuration = opening ? 2680 : 2350;
      doorTimerRef.current = setTimeout(() => {
        setDoorState(opening ? 'OPEN' : 'CLOSED');
      }, testDuration);
    }
  };

  const handleBackgroundClick = () => {
    setSelectedDot(null);
  };

  const selectedPassenger = passengers.find(p => p.id === selectedDot);

  return (
    <div className={`dashboard-container ${isDangerActive ? 'danger-background' : ''}`} onClick={handleBackgroundClick}>
      <header className="header">
        <h1>ElevSafe 관제 시스템 — [RETINA-4SN 4D Radar 연동]</h1>
        <div className="spec-badge">
          <span>Range: 12m(Person) / 7m×7m</span> | <span>FoV: 90°(±45°)</span> | <span>Rate: 50ms</span>
          {/* 개발자 데이터 갱신 확인용 필요없음 지움*/}
          {timestampUs !== null && <span> | Time: {timestampUs}µs</span>}
          {isRadarStale && <span> | ⚠️ 레이더 데이터 오래됨</span>}
        </div>
      </header>

      <div className="main-content">

        <div className="left-panel" onClick={(e) => e.stopPropagation()}>
          <h2>승객 상세 정보</h2>
          {selectedPassenger ? (() => {
            const statusText = getStatusLabel(selectedPassenger.state, selectedPassenger.safety_state);
            const hasEmoji = statusText !== '알 수 없음';
            const statusIcon = hasEmoji ? statusText.split(' ')[0] : '❓';
            const statusLabel = hasEmoji ? statusText.slice(statusText.indexOf(' ') + 1) : statusText;

            return (
              <div className={`info-box ${getTheme(selectedPassenger.safety_state) === 'danger' ? 'alert' : ''}`}>
                {/* 1. 상단: ID 및 이름 */}
                <div className="info-header">
                  <span className="id-badge">ID #{selectedPassenger.id}</span>
                  <strong>
                    {selectedPassenger.label || `Passenger #${selectedPassenger.id}`}
                    {selectedPassenger.lost && ' (위치 예측 중)'}
                  </strong>
                </div>

                {/* 2. 중단: 남은 세로 공간을 채우는 대형 상태 표시창 */}
                <div className="status-hero">
                  <span className="status-icon">{statusIcon}</span>
                  <span className="status-label">{statusLabel}</span>
                </div>

                {/* 3. 하단: 큼직한 X / Y 좌표 2단 블록 */}
                <div className="coord-stack">
                  <div className="coord-row">
                    <span className="coord-title">X 좌표 (좌우)</span>
                    <span className="coord-value">{selectedPassenger.x.toFixed(2)} m</span>
                  </div>
                  <div className="coord-row">
                    <span className="coord-title">Y 좌표 (거리)</span>
                    <span className="coord-value">{selectedPassenger.y.toFixed(2)} m</span>
                  </div>
                </div>

                {/* 4. 최하단: 대형 선택 해제 버튼 */}
                <button onClick={() => setSelectedDot(null)}>선택 해제</button>
              </div>
            );
          })() : (
            <div className="empty-info">
              <span className="empty-icon">🔍</span>
              <p>도면에서 승객(점)을 클릭하면<br/>여기에 상세 정보가 표시됩니다.</p>
            </div>
          )}
        </div>

        <div className="visualization-section">
          <h2>엘리베이터 및 승강장 2D 평면도 (1cm = {SCALE}px Scale) — 감지 인원: {activePassengerCount}명</h2>
          
          <div className="canvas-container">
            {/* 데이터 끊김일 때 오버레이 표시 */}
            {isDataLost && (
              <div className="unknown-overlay">
                <span className="unknown-text">데이터 끊김</span>
              </div>
            )}

            <FloorPlan doorState={doorState}>

              {passengers.map(p => {
                const theme = getTheme(p.safety_state);
                // 수신 좌표 m를 cm로 바꾼 뒤 화면 배율을 적용합니다.
                const x_cm = p.x * 100;
                let y_cm = p.y * 100;

                // 화면 왜곡 로직: 문 바깥쪽(승강장 영역)인 경우에만 Y좌표 압축
                const doorOuterBoundary = -(CONFIG_CM.DOOR_THICKNESS / 2);
                if (y_cm < doorOuterBoundary) {
                  // 문 경계선을 넘어간 거리(음수)만큼만 압축 비율 적용
                  const overDistance = y_cm - doorOuterBoundary;
                  y_cm = doorOuterBoundary + (overDistance * WAITING_COMPRESSION);
                }

                const leftPos = (MAX_WIDTH / 2 + x_cm) * SCALE;
                // y=0은 문 두께 중앙, y 양수는 화면 위쪽입니다.
                const topPos = (CONFIG_CM.ELEV_DEPTH - y_cm + (CONFIG_CM.DOOR_THICKNESS / 2)) * SCALE;
                const isSelected = selectedDot === p.id ? 'selected-glow' : '';

                // LOST 클래스 및 투명도(0~1 보정, 기본값 1) 계산
                const isLostClass = p.lost ? 'is-lost' : '';
                const displayAlpha = typeof p.display_alpha === 'number'
                  ? Math.min(1, Math.max(0, p.display_alpha))
                  : 1;

                return (
                <div 
                  key={p.id} 
                  className={`passenger-dot ${theme} ${isSelected} ${isLostClass}`}
                  style={{ left: leftPos, top: topPos, opacity: displayAlpha }}
                  onClick={(e) => {
                    e.stopPropagation();
                    setSelectedDot(p.id);
                  }}
                >

                  <div
                    className="dot-core"
                    style={p.lost ? { border: '1.5px dashed rgba(255, 255, 255, 0.9)' } : undefined}
                  ></div>
                </div>
              );
            })}

            </FloorPlan>
          </div>
        </div>

        <div className="side-panel">
          
          <div className="control-panel">
            <h2>능동 안전 제어 (Door Control)</h2>
            <div className="status-box">
              <h3>현재 도어 상태</h3>
              <div
                className={`status-indicator ${
                  doorState === 'OPEN' || doorState === 'OPENING' ? 'normal-open' : 'normal-close'
                } ${measuredDoorState ? 'status-indicator--two-line' : ''}`}
              >
                {measuredDoorState ? (
                  <>
                    <div className="door-status-measured">
                      레이더 측정 문: {measuredDoorState}
                    </div>
                    <div className="door-status-model">
                      문 모형(제어 결과): {doorState}
                    </div>
                  </>
                ) : (
                  <>
                    {doorState === 'OPEN' && '🟢 DOOR OPEN (열림)'}
                    {doorState === 'CLOSED' && '🔵 DOOR CLOSED (닫힘)'}
                    {doorState === 'OPENING' && '⏳ DOOR OPENING (열리는 중)'}
                    {doorState === 'CLOSING' && '⏳ DOOR CLOSING (닫히는 중)'}
                    {doorState === 'UNKNOWN' && '❓ DOOR UNKNOWN (확인 중)'}
                  </>
                )}
              </div>

              <div className="command-display">
                최근 제어 명령 (door_command) : 
                <span className={doorCommand === 'HOLD' ? 'text-danger' : 'text-normal'}>
                  {doorCommand === null ? ' null (없음)' : ` ${doorCommand}`}
                </span>
              </div>

              <div className="control-buttons">

                {doorState === 'CLOSED' || doorState === 'CLOSING' ? (
                  <button onClick={() => handleDoorCommand('OPEN')} className="btn-open">강제 OPEN</button>
                ) : (
                  <button onClick={() => handleDoorCommand('HOLD')} className="btn-hold">강제 HOLD</button>
                )}
                <button onClick={() => handleDoorCommand('CLOSE')} className="btn-close">강제 CLOSE</button>
              </div>
            </div>
          </div>

          <div className="log-monitor">
            <h2>실시간 시스템 로그 (Terminal)</h2>
            <div className="terminal-window">
              {systemLogs.map((log, index) => (
                <p key={index} className={log.includes('FALL') || log.includes('HOLD') || log.includes('IMMOBILE') || log.includes('오류') ? 'log-danger' : ''}>
                  {log}
                </p>
              ))}
            </div>
          </div>
        </div>
      </div>
    </div>
  );
}

export default App;
