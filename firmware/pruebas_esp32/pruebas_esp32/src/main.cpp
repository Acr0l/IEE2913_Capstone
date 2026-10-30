// ============================================================================
//  Banco de pruebas de presión (Holter IEE2913) — ESP32, Arduino, PlatformIO
//  Control 100 % por serial (sin WiFi/BT). Protocolo ASCII, una línea por mensaje.
//
//  Salidas (compuerta de cada IRFZ44N):  bomba = GPIO17 (D17), válvula = GPIO16 (D16)
//  Duty lógico = fracción del periodo con la carga ENERGIZADA (bomba andando / válvula
//  energizada). Válvula NA: energizada = cerrada.
//    INV = 1  -> salida ACTIVA EN BAJO (valor por defecto; es el circuito de Ben: GND activa).
//                APAGADO   -> el pin queda fijo en 3.3 V (sin PWM, ledc_stop con nivel 1).
//                ENCENDIDO -> PWM donde el pin está en GND durante duty % del periodo.
//    INV = 0  -> salida activa en alto: APAGADO = GND fijo, ENCENDIDO = pin alto duty %.
//    INV solo cambia la polaridad eléctrica; el sentido lógico (duty más alto = más energía)
//    no cambia. Solo se puede modificar con la salida APAGADA.
//
//  ESP32 -> PC
//    D,<t_ms>,<mmHg>,<dc_mV>,<ac_mV>,<fase>,<bomba_pin_%>,<valvula_pin_%>,<shunt_uV>,<vbus_mV>   (200 Hz)
//      shunt_uV / vbus_mV: INA219 (0 si no hay INA219; ver campo ina de la línea S)
//    S,<fault>,<vno>,
//      <pEn>,<pTgt>,<pPhys>,<pHz>,<pSsEn>,<pSsStart>,<pSsMs>,<pInv>,
//      <vEn>,<vTgt>,<vPhys>,<vHz>,<vSsEn>,<vSsStart>,<vSsMs>,<vInv>,
//      <offset_mV>,<mV_por_mmHg>,<limite_mmHg>,<wdt_ms>,<ina_ok>             (5 Hz)
//    X,<estado>,<t_examen_ms>,<pendiente_mmHg_s>,<pend_valida>,<apertura_%>,<motivo>,<millis_esp>   (5 Hz y tras cada comando)
//    I,<texto>  informativo      E,<texto>  error
//    fase: 0 reposo, 1 inflando, 2 espera, 3 desinflando, 4 fin, 5 abortado
//
//  PC -> ESP32  (terminar con \n; mayúsculas o minúsculas)
//    PUMP|VALVE ON | OFF | DUTY <0-100> | HZ <5-40000> | INV <0|1>   (INV 1 = activo en bajo)
//    PUMP|VALVE SS <0|1> <inicio_%> <rampa_ms>
//    EXAM TARGET <mmHg>                 presión a la que se apaga la bomba
//    EXAM PUMP <duty%> <ss 0|1> <inicio%> <rampa_ms>
//    EXAM HOLD <ms>   EXAM END <mmHg>   EXAM TMAX <s>
//    EXAM MODE <0|1|2>                  0 = apertura fija, 1 = PID de pendiente,
//                                       2 = apertura comandada por el PC (calibración del PID)
//    EXAM OPEN <apertura%>              solo en DESINFLADO con MODE 2
//    EXAM FIXED <apertura%>
//    EXAM PID <pend_mmHg_s> <kp> <ki> <kd> <apert_ini%> <apert_min%> <apert_max%> <ventana_s>
//    EXAM START | EXAM STOP
//    ALLOFF  CLEAR  ZERO  CAL <mV/mmHg>  OFFSET <mV>  LIMIT <mmHg>  WDT <ms>  PING  STATUS  INA
//
//  "Apertura" (0-100 %) = cuánto desfoga la válvula; el firmware la traduce a duty
//  según el tipo de válvula (VALVE_NORMALLY_OPEN) y la casilla INV.
// ============================================================================
#include <Arduino.h>
#include <Preferences.h>
#include <Wire.h>
#include <driver/ledc.h>
#include <soc/soc_caps.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

// ============================ CONFIGURACIÓN =================================
// Números = GPIO (en la placa "D4" = GPIO4, "D17" = GPIO17, etc.).
// OJO: en módulos ESP32-WROVER (con PSRAM) GPIO16 y GPIO17 están ocupados por la PSRAM.
constexpr int PIN_DC    = 19;    // presión DC               (ADC2_CH0)
constexpr int PIN_AC    = 18;    // presión AC acondicionada (ADC2_CH2) -- GPIO2 es pin de arranque
constexpr int PIN_PUMP  = 17;   // compuerta del IRFZ44N de la bomba
constexpr int PIN_VALVE = 16;   // compuerta del IRFZ44N de la válvula

// INA219 (opcional): mide corriente y tensión de la alimentación de los actuadores.
// Cableado: Vin+ a la fuente, Vin- a la carga (bomba + válvula), GND común, SDA/SCL abajo.
// Si no responde en el arranque queda desactivado y todo lo demás funciona igual (comando INA reintenta).
#ifndef USE_INA219
#define USE_INA219 1
#endif
constexpr int     PIN_SDA     = 21;   // I2C por defecto del DevKit (GPIO21/22 no chocan con los demás pines)
constexpr int     PIN_SCL     = 22;
constexpr uint8_t INA219_ADDR = 0x40; // A0=A1=GND
constexpr uint16_t INA219_CFG = 0x3D57; // 32 V, PGA/8 (±320 mV), shunt y bus 12 bit x4 muestras (2.1 ms c/u), continuo

constexpr uint32_t BAUD       = 460800;
constexpr uint32_t SAMPLE_HZ  = 200;
constexpr int      OVERSAMPLE = 16;      // lecturas ADC promediadas por muestra

// 1 = válvula normalmente abierta (sin energía ventea a la atmósfera). Es el caso del proyecto.
// Se puede cambiar con  build_flags = -DVALVE_NORMALLY_OPEN=0  en platformio.ini
#ifndef VALVE_NORMALLY_OPEN
#define VALVE_NORMALLY_OPEN 1
#endif
constexpr bool VALVE_NO = (VALVE_NORMALLY_OPEN != 0);

constexpr uint32_t PUMP_HZ_DEFAULT  = 20000;   // inaudible
constexpr uint32_t VALVE_HZ_DEFAULT = 10;      // PWM lento: el volumen neumático hace de filtro (opción B)

// Conversión por defecto (se sobrescribe con ZERO / CAL y queda en memoria flash)
constexpr float DEFAULT_OFFSET_MV   = 200.0f;   // mV a 0 mmHg
constexpr float DEFAULT_SLOPE       = 8.3333f;  // mV por mmHg (2.5 V / 300 mmHg)
constexpr float DEFAULT_LIMIT_MMHG  = 300.0f;
constexpr float LIMIT_MAX_MMHG      = 320.0f;
constexpr uint32_t DEFAULT_WDT_MS   = 2000;

// Falla de sensor (cable suelto / cortocircuito) si el DC sale de este rango
constexpr float SENSOR_MIN_MV = 80.0f;
constexpr float SENSOR_MAX_MV = 3100.0f;

constexpr uint32_t INFLATE_TIMEOUT_MS = 120000;  // si no llega al objetivo: aborta (fuga, bomba mala)
constexpr int      SLOPE_HZ  = 20;               // tasa del estimador de pendiente y del PID
constexpr int      SLOPE_MAXN = 100;

// ============================ ESTADO GLOBAL =================================
#if SOC_LEDC_SUPPORT_HS_MODE
constexpr ledc_mode_t LEDC_MODE = LEDC_HIGH_SPEED_MODE;
#else
constexpr ledc_mode_t LEDC_MODE = LEDC_LOW_SPEED_MODE;
#endif

struct Act {
  const char*    name;
  int            pin;
  ledc_channel_t ch;
  ledc_timer_t   timer;
  bool     en       = false;
  bool     inv      = true;   // salida activa en bajo (apagado = 3.3 V)
  float    target   = 0;      // % lógico pedido
  float    cur      = 0;      // % lógico aplicado (incluye rampa)
  float    phys     = 0;      // % del periodo con el pin en ALTO (apagado: 0 o 100 según INV)
  bool     running  = false;  // el LEDC está generando PWM (si no: pin fijo en nivel inactivo)
  uint32_t freq;
  uint8_t  res      = 12;
  bool     ssEn     = false;  // partida suave
  float    ssStart  = 20;     // % inicial
  uint32_t ssMs     = 1000;   // duración de la rampa
  uint32_t tOn      = 0;
  bool     bypass   = false;  // ignora la partida suave
  Act(const char* n, int p, ledc_channel_t c, ledc_timer_t t, uint32_t f)
      : name(n), pin(p), ch(c), timer(t), freq(f) {}
};

static Act pump("PUMP",  PIN_PUMP,  LEDC_CHANNEL_0, LEDC_TIMER_0, PUMP_HZ_DEFAULT);
static Act valve("VALVE", PIN_VALVE, LEDC_CHANNEL_1, LEDC_TIMER_1, VALVE_HZ_DEFAULT);

static Preferences prefs;
static float    offsetMv, slopeMvPerMmHg, limitMmHg;
static uint32_t linkTimeoutMs;
static char     faultCode[16] = "OK";
static bool     faultLatched  = false;
static bool     linkLost      = false;
static uint32_t lastRxMs      = 0;
static int      overCnt = 0, sensCnt = 0;
static float    lastDcMv = 0, lastMmHg = 0;

static char    rxBuf[128];
static size_t  rxLen = 0;
static uint32_t nextSampleUs = 0, lastStatusMs = 0;
constexpr uint32_t SAMPLE_PERIOD_US = 1000000UL / SAMPLE_HZ;

// ---------------------------- examen ---------------------------------------
enum ExState : uint8_t { EX_IDLE = 0, EX_INFLATE, EX_HOLD, EX_DEFLATE, EX_DONE, EX_ABORT };
static const char* const EX_NAMES[] = {"IDLE", "INFLATE", "HOLD", "DEFLATE", "DONE", "ABORT"};

struct Exam {
  ExState  st = EX_IDLE;
  // parámetros
  float    target = 160, pumpDuty = 80, ssStart = 30;
  bool     ssEn = true;
  uint32_t ssMs = 1500, holdMs = 1000;
  float    endP = 20;
  uint32_t tmaxS = 240;
  uint8_t  mode = 1;                 // 0 = apertura fija, 1 = PID, 2 = apertura comandada por el PC
  float    fixedOpen = 30;
  float    slopeTgt = -2.0f;         // mmHg/s (negativa = bajando)
  float    kp = 2.0f, ki = 6.0f, kd = 0.0f;   // actúan sobre la apertura en %
  float    o0 = 30, omin = 0, omax = 100, winS = 1.5f;
  // ejecución
  uint32_t tStart = 0, tPhase = 0, tEnd = 0;
  uint8_t  reach = 0;
  float    iTerm = 0, prevE = 0, open = 0;
  bool     hasPrev = false;
  char     reason[24] = "";
};
static Exam ex;

static inline bool examActive() { return ex.st == EX_INFLATE || ex.st == EX_HOLD || ex.st == EX_DEFLATE; }

// ---------------------------- estimador de pendiente -----------------------
static float slBuf[SLOPE_MAXN];
static int   slHead = 0, slCnt = 0, slN = 30;
static float slAcc = 0; static int slAccN = 0;
static float slopeNow = 0; static bool slopeValid = false;
constexpr int SLOPE_DECIM = (int)(SAMPLE_HZ / SLOPE_HZ);

static void slopeReset() { slHead = 0; slCnt = 0; slAcc = 0; slAccN = 0; slopeValid = false; slopeNow = 0; }

// ============================ LEDC / ACTUADORES =============================
static uint8_t pickRes(uint32_t f) {
  int r = (int)floorf(log2f(80000000.0f / (float)f));
  if (r > 14) r = 14;
  if (r < 4)  r = 4;
  return (uint8_t)r;
}

static void configTimer(Act& a) {
  ledc_timer_config_t tc = {};
  tc.speed_mode      = LEDC_MODE;
  tc.duty_resolution = (ledc_timer_bit_t)a.res;
  tc.timer_num       = a.timer;
  tc.freq_hz         = a.freq;
  tc.clk_cfg         = LEDC_AUTO_CLK;
  ledc_timer_config(&tc);
}

// Nivel del pin cuando la carga está sin energía (apagado).
static inline float offPhys(const Act& a) { return a.inv ? 100.0f : 0.0f; }

// Apagado: pin fijo en el nivel inactivo (3.3 V si activo en bajo, GND si activo en alto), sin PWM.
static void outputOff(Act& a) {
  ledc_stop(LEDC_MODE, a.ch, a.inv ? 1 : 0);
  a.phys = offPhys(a);
  a.running = false;
}

// Encendido: PWM con el duty físico pedido (0-100 %).
static void outputPwm(Act& a, float physPct) {
  if (physPct < 0) physPct = 0;
  if (physPct > 100) physPct = 100;
  uint32_t full = 1u << a.res;
  uint32_t d = (uint32_t)lroundf(physPct * 0.01f * (float)full);
  if (d > full) d = full;
  ledc_set_duty(LEDC_MODE, a.ch, d);
  ledc_update_duty(LEDC_MODE, a.ch);
  a.phys = physPct;
  a.running = true;
}

static void initAct(Act& a) {
  a.res = pickRes(a.freq);
  configTimer(a);
  ledc_channel_config_t cc = {};
  cc.gpio_num   = a.pin;
  cc.speed_mode = LEDC_MODE;
  cc.channel    = a.ch;
  cc.intr_type  = LEDC_INTR_DISABLE;
  cc.timer_sel  = a.timer;
  cc.duty       = a.inv ? (1u << a.res) : 0;   // arranca ya en el nivel inactivo (sin pulso al configurar)
  cc.hpoint     = 0;
  ledc_channel_config(&cc);
  outputOff(a);
}

static void setFreq(Act& a, uint32_t f) {
  if (f < 5) f = 5;
  if (f > 40000) f = 40000;
  a.freq = f;
  a.res  = pickRes(f);
  configTimer(a);
  if (a.running) outputPwm(a, a.phys);   // apagado: sigue fijo en su nivel inactivo
}

static void setEn(Act& a, bool on) {
  if (on && !a.en) { a.tOn = millis(); a.bypass = false; }
  a.en = on;
}

static void updateAct(Act& a) {
  if (!a.en) {
    a.cur = 0;
    if (a.running || a.phys != offPhys(a)) outputOff(a);
    return;
  }
  float c = a.target;
  if (a.ssEn && !a.bypass) {
    uint32_t el = millis() - a.tOn;
    if (el < a.ssMs && a.ssStart < a.target)
      c = a.ssStart + (a.target - a.ssStart) * (float)el / (float)a.ssMs;
  }
  a.cur = c;
  float p = a.inv ? 100.0f - c : c;
  if (!a.running || fabsf(p - a.phys) > 0.05f) outputPwm(a, p);
}

// ---- traducción apertura <-> duty --------------------------------------
// Duty lógico = fracción energizada (la polaridad del pin la resuelve updateAct con INV).
// NA: energizada = cerrada. NC: energizada = abierta.
static bool deflIncreasesWithDuty() { return !VALVE_NO; }
static float openingToDuty(float o) { return deflIncreasesWithDuty() ? o : 100.0f - o; }

static void setValveOpening(float o) {
  if (o < 0) o = 0;
  if (o > 100) o = 100;
  setEn(valve, true);
  valve.bypass = true;               // el control no pasa por la partida suave
  valve.target = openingToDuty(o);
}

static void ventValve() {            // abrir del todo
  if (VALVE_NO) setEn(valve, false); // sin energía = abierta (pin en su nivel inactivo)
  else          setValveOpening(100);
}

// Estado seguro: bomba apagada y válvula venteando.
static void safeState() {
  setEn(pump, false);
  ventValve();
  updateAct(pump);
  updateAct(valve);
}

static void examAbort(const char* why);

static void setFault(const char* code) {
  if (faultLatched) return;
  faultLatched = true;
  strncpy(faultCode, code, sizeof(faultCode) - 1);
  safeState();
  Serial.printf("E,FALLA %s: actuadores en estado seguro (usa CLEAR)\n", code);
  examAbort(code);
}

// ============================ INA219 ========================================
static bool    inaOk = false;
static int32_t inaShuntUv = 0, inaBusMv = 0;   // shunt: 10 uV/LSB (±327 mV); bus: 4 mV/LSB (tensión en Vin-)
static uint8_t inaErr = 0;

#if USE_INA219
static bool inaWrite(uint8_t reg, uint16_t v) {
  Wire.beginTransmission(INA219_ADDR);
  Wire.write(reg); Wire.write((uint8_t)(v >> 8)); Wire.write((uint8_t)(v & 0xFF));
  return Wire.endTransmission() == 0;
}
static bool inaRead(uint8_t reg, uint16_t& v) {
  Wire.beginTransmission(INA219_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((int)INA219_ADDR, 2) != 2) return false;
  uint16_t hi = (uint16_t)Wire.read(), lo = (uint16_t)Wire.read();
  v = (uint16_t)((hi << 8) | lo);
  return true;
}
static void inaInit() {
  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setClock(400000);
  Wire.setTimeOut(10);
  inaOk = false; inaErr = 0; inaShuntUv = 0; inaBusMv = 0;
  Wire.beginTransmission(INA219_ADDR);
  if (Wire.endTransmission() != 0) return;          // no responde
  if (!inaWrite(0x00, 0x8000)) return;               // reset
  delay(2);
  if (!inaWrite(0x00, INA219_CFG)) return;
  inaOk = true;
}
static void inaPoll() {
  if (!inaOk) return;
  uint16_t bus, sh;
  if (inaRead(0x02, bus) && inaRead(0x01, sh)) {
    inaBusMv   = (int32_t)(bus >> 3) * 4;
    inaShuntUv = (int32_t)(int16_t)sh * 10;
    inaErr = 0;
  } else if (++inaErr >= 20) {
    inaOk = false; inaShuntUv = 0; inaBusMv = 0;
    Serial.println("E,INA219 sin respuesta: desactivado (comando INA para reintentar)");
  }
}
#else
static void inaInit() {}
static void inaPoll() {}
#endif

// ============================ ADC ===========================================
static float readMv(int pin) {
  uint32_t s = 0;
  for (int i = 0; i < OVERSAMPLE; i++) s += analogReadMilliVolts(pin);
  return (float)s / (float)OVERSAMPLE;
}

// ============================ EXAMEN ========================================
static void examAbort(const char* why) {
  if (!examActive()) return;
  strncpy(ex.reason, why, sizeof(ex.reason) - 1);
  ex.reason[sizeof(ex.reason) - 1] = '\0';
  ex.st = EX_ABORT;
  ex.tEnd = millis();
  safeState();
  Serial.printf("E,EXAMEN ABORTADO: %s\n", ex.reason);
}

static void examFinish() {
  setEn(pump, false);
  ventValve();
  updateAct(pump);
  updateAct(valve);
  ex.st = EX_DONE;
  ex.tEnd = millis();
  Serial.println("I,EXAMEN FIN: valvula abierta (venteo)");
}

static void pidReset() { ex.iTerm = ex.o0; ex.prevE = 0; ex.hasPrev = false; }

static void pidStep() {
  const float dt = 1.0f / (float)SLOPE_HZ;
  float rate = -slopeNow;              // mmHg/s hacia abajo (positivo = desinflando)
  float tgt  = -ex.slopeTgt;
  float e    = tgt - rate;             // > 0: desinfla poco -> abrir más
  float dterm = ex.hasPrev ? ex.kd * (e - ex.prevE) / dt : 0.0f;
  ex.prevE = e; ex.hasPrev = true;
  float ou = ex.kp * e + ex.iTerm + dterm;
  bool satHi = ou > ex.omax && e > 0, satLo = ou < ex.omin && e < 0;
  if (!satHi && !satLo) {              // anti-windup: no integra si empuja contra el tope
    ex.iTerm += ex.ki * e * dt;
    if (ex.iTerm > ex.omax) ex.iTerm = ex.omax;
    if (ex.iTerm < ex.omin) ex.iTerm = ex.omin;
  }
  float o = ex.kp * e + ex.iTerm + dterm;
  if (o > ex.omax) o = ex.omax;
  if (o < ex.omin) o = ex.omin;
  ex.open = o;
  setValveOpening(o);
}

static void slopeFeed(float mm) {
  slAcc += mm;
  if (++slAccN < SLOPE_DECIM) return;
  float v = slAcc / (float)slAccN;
  slAcc = 0; slAccN = 0;
  slBuf[slHead] = v;
  slHead = (slHead + 1) % SLOPE_MAXN;
  if (slCnt < SLOPE_MAXN) slCnt++;
  if (slCnt >= slN) {
    float mid = (slN - 1) * 0.5f, sxy = 0, sxx = 0;
    for (int i = 0; i < slN; i++) {
      float x = (float)i - mid;
      int idx = (slHead - slN + i + 2 * SLOPE_MAXN) % SLOPE_MAXN;
      sxy += x * slBuf[idx];
      sxx += x * x;
    }
    slopeNow = (sxy / sxx) * (float)SLOPE_HZ;
    slopeValid = true;
  }
  if (ex.st == EX_DEFLATE && ex.mode == 1 && slopeValid) pidStep();
}

static void examTick(float mmHg) {
  if (!examActive()) return;
  uint32_t now = millis();
  if (ex.st == EX_INFLATE) {
    if (mmHg >= ex.target) {
      if (++ex.reach >= 3) {
        setEn(pump, false);
        updateAct(pump);
        ex.st = EX_HOLD; ex.tPhase = now; ex.reach = 0;
      }
    } else {
      ex.reach = 0;
    }
    if (ex.st == EX_INFLATE && now - ex.tPhase > INFLATE_TIMEOUT_MS) examAbort("TIMEOUT_INFLADO");
  } else if (ex.st == EX_HOLD) {
    if (now - ex.tPhase >= ex.holdMs) {
      ex.st = EX_DEFLATE; ex.tPhase = now; ex.reach = 0;
      pidReset();
      ex.open = (ex.mode == 1) ? ex.o0 : (ex.mode == 0 ? ex.fixedOpen : 0.0f);   // modo 2: parte cerrada, manda el PC
      setValveOpening(ex.open);
      updateAct(valve);
    }
  } else if (ex.st == EX_DEFLATE) {
    if (mmHg <= ex.endP) { if (++ex.reach >= 3) examFinish(); } else ex.reach = 0;
    if (ex.st == EX_DEFLATE && now - ex.tPhase > ex.tmaxS * 1000UL) examAbort("TIMEOUT_DESINFLADO");
  }
}

static const char* examStart() {
  if (faultLatched)                    return "falla enclavada, usa CLEAR";
  if (examActive())                    return "examen ya en curso";
  if (ex.target > limitMmHg - 10.0f)   return "objetivo debe ser <= limite-10";
  if (lastMmHg > ex.target - 5.0f)     return "presion actual ya cerca del objetivo";
  setEn(pump, false);
  updateAct(pump);
  pump.target  = ex.pumpDuty;
  pump.ssEn    = ex.ssEn;
  pump.ssStart = ex.ssStart;
  pump.ssMs    = ex.ssMs;
  setValveOpening(0);                  // cerrada
  ex.open = 0;
  setEn(pump, true);
  ex.st = EX_INFLATE; ex.tStart = ex.tPhase = millis(); ex.tEnd = 0; ex.reach = 0;
  ex.reason[0] = '\0';
  updateAct(pump);
  updateAct(valve);
  return nullptr;
}

// ============================ TELEMETRÍA ====================================
static void sendStatus() {
  char b[300];
  int n = snprintf(b, sizeof b,
    "S,%s,%d,%d,%.1f,%.1f,%lu,%d,%.1f,%lu,%d,%d,%.1f,%.1f,%lu,%d,%.1f,%lu,%d,%.1f,%.4f,%.1f,%lu,%d\n",
    faultCode, VALVE_NO ? 1 : 0,
    pump.en, pump.target, pump.phys, (unsigned long)pump.freq, pump.ssEn, pump.ssStart, (unsigned long)pump.ssMs, pump.inv,
    valve.en, valve.target, valve.phys, (unsigned long)valve.freq, valve.ssEn, valve.ssStart, (unsigned long)valve.ssMs, valve.inv,
    offsetMv, slopeMvPerMmHg, limitMmHg, (unsigned long)linkTimeoutMs, inaOk ? 1 : 0);
  Serial.write((const uint8_t*)b, n);
}

static void sendExamStatus() {
  uint32_t t = 0;
  if (ex.st != EX_IDLE) t = (examActive() ? millis() : ex.tEnd) - ex.tStart;
  char b[140];
  int n = snprintf(b, sizeof b, "X,%s,%lu,%.3f,%d,%.1f,%s,%lu\n", EX_NAMES[ex.st], (unsigned long)t,
                   slopeNow, slopeValid ? 1 : 0, ex.open, ex.reason[0] ? ex.reason : "-", (unsigned long)millis());
  Serial.write((const uint8_t*)b, n);
}

static void sendAll() { sendStatus(); sendExamStatus(); }

static void sampleTick() {
  float dc = readMv(PIN_DC);
  float ac = readMv(PIN_AC);
  float mmHg = (dc - offsetMv) / slopeMvPerMmHg;
  lastDcMv = dc; lastMmHg = mmHg;

  if (!faultLatched && millis() > 1500) {
    if (mmHg > limitMmHg) { if (++overCnt >= 3) setFault("OVERPRESSURE"); } else overCnt = 0;
    if (dc < SENSOR_MIN_MV || dc > SENSOR_MAX_MV) { if (++sensCnt >= 10) setFault("SENSOR"); } else sensCnt = 0;
  }

  if (linkTimeoutMs && !linkLost && (pump.en || valve.en || examActive()) &&
      (millis() - lastRxMs > linkTimeoutMs)) {
    linkLost = true;
    safeState();
    Serial.println("E,LINK timeout: actuadores en estado seguro");
    examAbort("LINK");
  }

  examTick(mmHg);
  slopeFeed(mmHg);
  updateAct(pump);
  updateAct(valve);

  inaPoll();
  char buf[128];
  int n = snprintf(buf, sizeof buf, "D,%lu,%.2f,%.1f,%.1f,%d,%.1f,%.1f,%ld,%ld\n", (unsigned long)millis(),
                   mmHg, dc, ac, (int)ex.st, pump.phys, valve.phys, (long)inaShuntUv, (long)inaBusMv);
  Serial.write((const uint8_t*)buf, n);
}

// ============================ COMANDOS ======================================
static bool parseF(const char* s, float& out) {
  if (!s) return false;
  char* e; out = strtof(s, &e);
  return e != s && *e == '\0';
}
static bool nextF(char** sv, float& out) { return parseF(strtok_r(nullptr, " ,\t", sv), out); }

static void ok()               { Serial.println("I,OK"); }
static void err(const char* m) { Serial.printf("E,%s\n", m); }

static void saveInv() { prefs.putBool("pal", pump.inv); prefs.putBool("val", valve.inv); }

static void cmdActuator(Act& a, char* sub, char** sv) {
  if (!sub) { err("falta subcomando"); return; }
  if (examActive()) { err("examen en curso: usa EXAM STOP"); return; }
  if (!strcmp(sub, "ON")) {
    if (faultLatched) { err("falla enclavada, usa CLEAR"); return; }
    setEn(a, true); updateAct(a); ok();
  } else if (!strcmp(sub, "OFF")) {
    setEn(a, false); updateAct(a); ok();
  } else if (!strcmp(sub, "DUTY")) {
    float x; if (!nextF(sv, x)) { err("DUTY x"); return; }
    a.target = constrain(x, 0.0f, 100.0f); ok();
  } else if (!strcmp(sub, "HZ")) {
    float x; if (!nextF(sv, x)) { err("HZ x"); return; }
    setFreq(a, (uint32_t)x); ok();
  } else if (!strcmp(sub, "INV")) {
    float x; if (!nextF(sv, x)) { err("INV 0|1"); return; }
    if (a.en) { err("apaga la salida antes de cambiar INV"); return; }
    a.inv = x != 0; saveInv(); updateAct(a); ok();
  } else if (!strcmp(sub, "SS")) {
    float e, s, m;
    if (!nextF(sv, e) || !nextF(sv, s) || !nextF(sv, m)) { err("SS en inicio_% rampa_ms"); return; }
    a.ssEn = e != 0; a.ssStart = constrain(s, 0.0f, 100.0f);
    a.ssMs = (uint32_t)constrain(m, 0.0f, 60000.0f); ok();
  } else {
    err("subcomando desconocido");
  }
}

static void cmdExam(char* sub, char** sv) {
  if (!sub) { err("falta subcomando"); return; }
  float a, b, c, d, e, f, g, h;
  if (!strcmp(sub, "START")) {
    const char* m = examStart();
    if (m) err(m); else ok();
  } else if (!strcmp(sub, "STOP")) {
    if (examActive()) examAbort("STOP"); else { ex.st = EX_IDLE; ex.reason[0] = '\0'; }
    ok();
  } else if (!strcmp(sub, "OPEN")) {
    if (ex.st != EX_DEFLATE || ex.mode != 2) { err("OPEN solo en DESINFLADO con MODE 2"); return; }
    if (!nextF(sv, a)) { err("OPEN apertura%"); return; }
    ex.open = constrain(a, 0.0f, 100.0f);
    setValveOpening(ex.open);
    ok();
  } else if (examActive()) {
    err("examen en curso");
  } else if (!strcmp(sub, "TARGET")) {
    if (!nextF(sv, a) || a < 20 || a > LIMIT_MAX_MMHG) { err("TARGET 20..320"); return; }
    ex.target = a; ok();
  } else if (!strcmp(sub, "PUMP")) {
    if (!nextF(sv, a) || !nextF(sv, b) || !nextF(sv, c) || !nextF(sv, d)) { err("PUMP duty ss inicio rampa_ms"); return; }
    ex.pumpDuty = constrain(a, 0.0f, 100.0f); ex.ssEn = b != 0;
    ex.ssStart = constrain(c, 0.0f, 100.0f); ex.ssMs = (uint32_t)constrain(d, 0.0f, 60000.0f); ok();
  } else if (!strcmp(sub, "HOLD")) {
    if (!nextF(sv, a) || a < 0) { err("HOLD ms"); return; }
    ex.holdMs = (uint32_t)constrain(a, 0.0f, 60000.0f); ok();
  } else if (!strcmp(sub, "END")) {
    if (!nextF(sv, a) || a < 0) { err("END mmHg"); return; }
    ex.endP = constrain(a, 0.0f, 250.0f); ok();
  } else if (!strcmp(sub, "TMAX")) {
    if (!nextF(sv, a) || a < 10) { err("TMAX s >= 10"); return; }
    ex.tmaxS = (uint32_t)constrain(a, 10.0f, 1200.0f); ok();
  } else if (!strcmp(sub, "MODE")) {
    if (!nextF(sv, a)) { err("MODE 0|1|2"); return; }
    ex.mode = (a >= 1.5f) ? 2 : (a != 0 ? 1 : 0); ok();
  } else if (!strcmp(sub, "FIXED")) {
    if (!nextF(sv, a)) { err("FIXED apertura%"); return; }
    ex.fixedOpen = constrain(a, 0.0f, 100.0f); ok();
  } else if (!strcmp(sub, "PID")) {
    if (!nextF(sv, a) || !nextF(sv, b) || !nextF(sv, c) || !nextF(sv, d) ||
        !nextF(sv, e) || !nextF(sv, f) || !nextF(sv, g) || !nextF(sv, h)) { err("PID pend kp ki kd o0 omin omax ventana_s"); return; }
    if (a >= -0.05f || a < -20.0f)     { err("pendiente objetivo debe estar entre -20 y -0.05"); return; }
    if (f >= g)                         { err("apertura min debe ser < max"); return; }
    ex.slopeTgt = a; ex.kp = b; ex.ki = c; ex.kd = d;
    ex.omin = constrain(f, 0.0f, 100.0f); ex.omax = constrain(g, 0.0f, 100.0f);
    ex.o0 = constrain(e, ex.omin, ex.omax);
    ex.winS = constrain(h, 0.5f, 4.5f);
    slN = (int)lroundf(ex.winS * SLOPE_HZ);
    if (slN < 10) slN = 10;
    if (slN > SLOPE_MAXN) slN = SLOPE_MAXN;
    slopeReset();
    ok();
  } else {
    err("subcomando EXAM desconocido");
  }
}

static void handleLine(char* line) {
  for (char* p = line; *p; ++p) *p = (char)toupper((unsigned char)*p);
  char* sv;
  char* tok = strtok_r(line, " ,\t", &sv);
  if (!tok) return;

  if      (!strcmp(tok, "PING"))   { /* solo refresca lastRxMs */ }
  else if (!strcmp(tok, "PUMP"))   cmdActuator(pump,  strtok_r(nullptr, " ,\t", &sv), &sv);
  else if (!strcmp(tok, "VALVE"))  cmdActuator(valve, strtok_r(nullptr, " ,\t", &sv), &sv);
  else if (!strcmp(tok, "EXAM"))   cmdExam(strtok_r(nullptr, " ,\t", &sv), &sv);
  else if (!strcmp(tok, "ALLOFF")) { examAbort("ALLOFF"); safeState(); ok(); }
  else if (!strcmp(tok, "STATUS")) { /* se responde abajo */ }
  else if (!strcmp(tok, "INA")) {
#if USE_INA219
    inaInit();
    Serial.println(inaOk ? "I,INA219 OK" : "E,INA219 no responde (revisa SDA/SCL/direccion)");
#else
    err("firmware compilado sin INA219 (USE_INA219=0)");
#endif
  }
  else if (!strcmp(tok, "CLEAR")) {
    if (!faultLatched) { Serial.println("I,sin falla"); }
    else if (lastMmHg >= limitMmHg - 5.0f || lastDcMv < SENSOR_MIN_MV || lastDcMv > SENSOR_MAX_MV) {
      err("la condicion de falla sigue presente");
    } else {
      faultLatched = false; strcpy(faultCode, "OK");
      overCnt = sensCnt = 0;
      if (ex.st == EX_ABORT) { ex.st = EX_IDLE; ex.reason[0] = '\0'; }
      ok();
    }
  }
  else if (!strcmp(tok, "ZERO")) {
    if (pump.en || examActive()) { err("apaga la bomba / detén el examen antes de ZERO"); }
    else {
      float s = 0; for (int i = 0; i < 64; i++) s += readMv(PIN_DC);
      offsetMv = s / 64.0f; prefs.putFloat("off", offsetMv);
      Serial.printf("I,ZERO offset=%.1f mV\n", offsetMv);
    }
  }
  else if (!strcmp(tok, "CAL")) {
    float x; if (!nextF(&sv, x) || x < 2.0f || x > 30.0f) err("CAL 2..30 mV/mmHg");
    else { slopeMvPerMmHg = x; prefs.putFloat("slp", x); ok(); }
  }
  else if (!strcmp(tok, "OFFSET")) {   // offset a 0 mmHg obtenido de una calibración (mV)
    float x; if (!nextF(&sv, x) || x < 0.0f || x > 3300.0f) err("OFFSET 0..3300 mV");
    else { offsetMv = x; prefs.putFloat("off", x); ok(); }
  }
  else if (!strcmp(tok, "LIMIT")) {
    float x; if (!nextF(&sv, x)) err("LIMIT x");
    else { limitMmHg = constrain(x, 20.0f, LIMIT_MAX_MMHG); prefs.putFloat("lim", limitMmHg); ok(); }
  }
  else if (!strcmp(tok, "WDT")) {
    float x; if (!nextF(&sv, x) || x < 0) err("WDT ms");
    else { linkTimeoutMs = (uint32_t)x; prefs.putUInt("wdt", linkTimeoutMs); ok(); }
  }
  else { err("comando desconocido"); return; }

  if (strcmp(tok, "PING")) sendAll();   // la GUI ve el estado real de inmediato
}

static void readSerial() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n') {
      rxBuf[rxLen] = '\0';
      rxLen = 0;
      lastRxMs = millis(); linkLost = false;
      handleLine(rxBuf);
    } else if (c != '\r') {
      if (rxLen < sizeof(rxBuf) - 1) rxBuf[rxLen++] = c;
      else rxLen = 0;   // línea demasiado larga: descartar
    }
  }
}

// ============================ SETUP / LOOP ==================================
void setup() {
  // Primero: salidas en su nivel inactivo (3.3 V si activo en bajo), antes de cualquier otra cosa.
  prefs.begin("bench", false);
  pump.inv  = prefs.getBool("pal", true);
  valve.inv = prefs.getBool("val", true);
  pinMode(PIN_PUMP, OUTPUT);  digitalWrite(PIN_PUMP,  pump.inv  ? HIGH : LOW);
  pinMode(PIN_VALVE, OUTPUT); digitalWrite(PIN_VALVE, valve.inv ? HIGH : LOW);

  Serial.setRxBufferSize(512);
  Serial.begin(BAUD);

  offsetMv       = prefs.getFloat("off", DEFAULT_OFFSET_MV);
  slopeMvPerMmHg = prefs.getFloat("slp", DEFAULT_SLOPE);
  limitMmHg      = prefs.getFloat("lim", DEFAULT_LIMIT_MMHG);
  linkTimeoutMs  = prefs.getUInt("wdt", DEFAULT_WDT_MS);

  analogReadResolution(12);
  analogSetPinAttenuation(PIN_DC, ADC_11db);
  analogSetPinAttenuation(PIN_AC, ADC_11db);

  initAct(pump);
  initAct(valve);
  if (USE_INA219) inaInit();

  lastRxMs = millis();
  nextSampleUs = micros() + SAMPLE_PERIOD_US;
  Serial.printf("I,BOOT banco de presion listo (INA219 %s)\n", inaOk ? "OK" : "no detectado");
}

void loop() {
  readSerial();

  uint32_t nowUs = micros();
  if ((int32_t)(nowUs - nextSampleUs) >= 0) {
    if ((int32_t)(nowUs - nextSampleUs) > (int32_t)(2 * SAMPLE_PERIOD_US)) nextSampleUs = nowUs;
    nextSampleUs += SAMPLE_PERIOD_US;
    sampleTick();
  }

  uint32_t nowMs = millis();
  if (nowMs - lastStatusMs >= 200) { lastStatusMs = nowMs; sendAll(); }
}
