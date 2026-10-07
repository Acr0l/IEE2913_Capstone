// ============================================================================
//  Banco de pruebas de presión (Holter IEE2913) — ESP32, Arduino, PlatformIO
//  Control 100 % por serial (sin WiFi/BT). Protocolo ASCII, una línea por mensaje.
//
//  ESP32 -> PC
//    D,<t_ms>,<mmHg>,<dc_mV>,<ac_mV>              (SAMPLE_HZ veces por segundo)
//    S,<fault>,<pEn>,<pTgt>,<pCur>,<pHz>,<pSsEn>,<pSsStart>,<pSsMs>,
//        <vEn>,<vTgt>,<vCur>,<vHz>,<vSsEn>,<vSsStart>,<vSsMs>,
//        <offset_mV>,<slope_mV_per_mmHg>,<limit_mmHg>,<wdt_ms>   (5 veces por segundo)
//    I,<texto>   informativo        E,<texto>   error
//
//  PC -> ESP32  (terminar con \n; mayúsculas o minúsculas)
//    PUMP|VALVE ON | OFF
//    PUMP|VALVE DUTY <0-100>              % de tiempo energizado
//    PUMP|VALVE HZ <5-40000>              frecuencia del PWM
//    PUMP|VALVE SS <0|1> <inicio_%> <rampa_ms>   partida suave
//    ALLOFF            bomba y válvula a estado seguro
//    CLEAR             despeja una falla enclavada
//    ZERO              presión atmosférica actual = 0 mmHg (bomba debe estar apagada)
//    CAL <mV_por_mmHg> pendiente del sensor      LIMIT <mmHg>  corte por sobrepresión
//    WDT <ms>          timeout de enlace (0 = desactivado)   PING   latido   STATUS
// ============================================================================
#include <Arduino.h>
#include <Preferences.h>
#include <driver/ledc.h>
#include <soc/soc_caps.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

// ============================ CONFIGURACIÓN =================================
// Números = GPIO (en la placa "D4" = GPIO4, "D2" = GPIO2).
constexpr int PIN_DC    = 4;    // presión DC           (ADC2_CH0)
constexpr int PIN_AC    = 2;    // presión AC acondicionada (ADC2_CH2) -- ver nota GPIO2
constexpr int PIN_PUMP  = 25;   // gate del IRFZ44N de la bomba
constexpr int PIN_VALVE = 26;   // gate del IRFZ44N de la válvula

constexpr uint32_t BAUD       = 460800;
constexpr uint32_t SAMPLE_HZ  = 200;
constexpr int      OVERSAMPLE = 16;      // lecturas ADC promediadas por muestra

// true  = válvula normalmente abierta: sin energía ventea a la atmósfera.
constexpr bool VALVE_NO = true;

// Conversión por defecto (se sobrescribe con ZERO / CAL y queda en memoria flash)
constexpr float DEFAULT_OFFSET_MV   = 200.0f;   // mV a 0 mmHg
constexpr float DEFAULT_SLOPE       = 8.3333f;  // mV por mmHg (2.5 V / 300 mmHg)
constexpr float DEFAULT_LIMIT_MMHG  = 300.0f;
constexpr float LIMIT_MAX_MMHG      = 320.0f;
constexpr uint32_t DEFAULT_WDT_MS   = 2000;

// Falla de sensor (cable suelto / cortocircuito) si el DC sale de este rango
constexpr float SENSOR_MIN_MV = 80.0f;
constexpr float SENSOR_MAX_MV = 3100.0f;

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
  float    target   = 0;      // % pedido
  float    cur      = 0;      // % aplicado ahora (incluye rampa)
  float    applied  = 0;      // último % escrito al LEDC
  uint32_t freq     = 1000;
  uint8_t  res      = 12;
  bool     ssEn     = false;  // partida suave
  float    ssStart  = 20;     // % inicial
  uint32_t ssMs     = 1000;   // duración de la rampa
  uint32_t tOn      = 0;
  bool     bypass   = false;  // ignora partida suave (estado seguro)
  Act(const char* n, int p, ledc_channel_t c, ledc_timer_t t) : name(n), pin(p), ch(c), timer(t) {}
};

static Act pump("PUMP",  PIN_PUMP,  LEDC_CHANNEL_0, LEDC_TIMER_0);
static Act valve("VALVE", PIN_VALVE, LEDC_CHANNEL_1, LEDC_TIMER_1);

static Preferences prefs;
static float    offsetMv, slopeMvPerMmHg, limitMmHg;
static uint32_t linkTimeoutMs;
static char     faultCode[16] = "OK";
static bool     faultLatched  = false;
static bool     linkLost      = false;
static uint32_t lastRxMs      = 0;
static int      overCnt = 0, sensCnt = 0;
static float    lastDcMv = 0, lastMmHg = 0;

static char    rxBuf[96];
static size_t  rxLen = 0;
static uint32_t nextSampleUs = 0, lastStatusMs = 0;
constexpr uint32_t SAMPLE_PERIOD_US = 1000000UL / SAMPLE_HZ;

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

static void applyDuty(Act& a, float pct) {
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  uint32_t maxd = (1u << a.res) - 1;
  uint32_t d = (uint32_t)lroundf(pct * 0.01f * (float)maxd);
  ledc_set_duty(LEDC_MODE, a.ch, d);
  ledc_update_duty(LEDC_MODE, a.ch);
  a.applied = pct;
}

static void initAct(Act& a, uint32_t freq) {
  a.freq = freq;
  a.res  = pickRes(freq);
  configTimer(a);
  ledc_channel_config_t cc = {};
  cc.gpio_num   = a.pin;
  cc.speed_mode = LEDC_MODE;
  cc.channel    = a.ch;
  cc.intr_type  = LEDC_INTR_DISABLE;
  cc.timer_sel  = a.timer;
  cc.duty       = 0;
  cc.hpoint     = 0;
  ledc_channel_config(&cc);
  a.applied = 0;
}

static void setFreq(Act& a, uint32_t f) {
  if (f < 5) f = 5;
  if (f > 40000) f = 40000;
  a.freq = f;
  a.res  = pickRes(f);
  configTimer(a);
  applyDuty(a, a.cur);
}

static void setEn(Act& a, bool on) {
  if (on && !a.en) { a.tOn = millis(); a.bypass = false; }
  a.en = on;
}

static void updateAct(Act& a) {
  float c;
  if (!a.en) {
    c = 0;
  } else if (a.ssEn && !a.bypass) {
    uint32_t el = millis() - a.tOn;
    if (el < a.ssMs && a.ssStart < a.target)
      c = a.ssStart + (a.target - a.ssStart) * (float)el / (float)a.ssMs;
    else
      c = a.target;
  } else {
    c = a.target;
  }
  a.cur = c;
  if (fabsf(c - a.applied) > 0.05f) applyDuty(a, c);
}

// Estado seguro: bomba apagada; válvula sin energía (NA ventea) o energizada (NC ventea).
static void safeState() {
  setEn(pump, false);
  if (VALVE_NO) {
    setEn(valve, false);
  } else {
    valve.en = true; valve.target = 100; valve.bypass = true;
  }
  updateAct(pump);
  updateAct(valve);
}

static void setFault(const char* code) {
  if (faultLatched) return;
  faultLatched = true;
  strncpy(faultCode, code, sizeof(faultCode) - 1);
  safeState();
  Serial.printf("E,FALLA %s: actuadores en estado seguro (usa CLEAR)\n", code);
}

// ============================ ADC ===========================================
static float readMv(int pin) {
  uint32_t s = 0;
  for (int i = 0; i < OVERSAMPLE; i++) s += analogReadMilliVolts(pin);
  return (float)s / (float)OVERSAMPLE;
}

static void sampleTick() {
  float dc = readMv(PIN_DC);
  float ac = readMv(PIN_AC);
  float mmHg = (dc - offsetMv) / slopeMvPerMmHg;
  lastDcMv = dc; lastMmHg = mmHg;

  if (!faultLatched && millis() > 1500) {
    if (mmHg > limitMmHg) { if (++overCnt >= 3) setFault("OVERPRESSURE"); } else overCnt = 0;
    if (dc < SENSOR_MIN_MV || dc > SENSOR_MAX_MV) { if (++sensCnt >= 10) setFault("SENSOR"); } else sensCnt = 0;
  }

  if (linkTimeoutMs && !linkLost && (pump.en || valve.en) && (millis() - lastRxMs > linkTimeoutMs)) {
    linkLost = true;
    safeState();
    Serial.println("E,LINK timeout: actuadores en estado seguro");
  }

  updateAct(pump);
  updateAct(valve);

  char buf[80];
  int n = snprintf(buf, sizeof buf, "D,%lu,%.2f,%.1f,%.1f\n", (unsigned long)millis(), mmHg, dc, ac);
  Serial.write((const uint8_t*)buf, n);
}

static void sendStatus() {
  char b[256];
  int n = snprintf(b, sizeof b,
    "S,%s,%d,%.1f,%.1f,%lu,%d,%.1f,%lu,%d,%.1f,%.1f,%lu,%d,%.1f,%lu,%.1f,%.4f,%.1f,%lu\n",
    faultCode,
    pump.en, pump.target, pump.cur, (unsigned long)pump.freq, pump.ssEn, pump.ssStart, (unsigned long)pump.ssMs,
    valve.en, valve.target, valve.cur, (unsigned long)valve.freq, valve.ssEn, valve.ssStart, (unsigned long)valve.ssMs,
    offsetMv, slopeMvPerMmHg, limitMmHg, (unsigned long)linkTimeoutMs);
  Serial.write((const uint8_t*)b, n);
}

// ============================ COMANDOS ======================================
static bool parseF(const char* s, float& out) {
  if (!s) return false;
  char* e; out = strtof(s, &e);
  return e != s && *e == '\0';
}

static void ok()                  { Serial.println("I,OK"); }
static void err(const char* m)    { Serial.printf("E,%s\n", m); }

static void cmdActuator(Act& a, char* sub, char** sv) {
  if (!sub) { err("falta subcomando"); return; }
  if (!strcmp(sub, "ON")) {
    if (faultLatched) { err("falla enclavada, usa CLEAR"); return; }
    setEn(a, true); ok();
  } else if (!strcmp(sub, "OFF")) {
    setEn(a, false); ok();
  } else if (!strcmp(sub, "DUTY")) {
    float x; if (!parseF(strtok_r(nullptr, " ,\t", sv), x)) { err("DUTY x"); return; }
    a.target = constrain(x, 0.0f, 100.0f); ok();
  } else if (!strcmp(sub, "HZ")) {
    float x; if (!parseF(strtok_r(nullptr, " ,\t", sv), x)) { err("HZ x"); return; }
    setFreq(a, (uint32_t)x); ok();
  } else if (!strcmp(sub, "SS")) {
    float e, s, m;
    if (!parseF(strtok_r(nullptr, " ,\t", sv), e) || !parseF(strtok_r(nullptr, " ,\t", sv), s) ||
        !parseF(strtok_r(nullptr, " ,\t", sv), m)) { err("SS en inicio_% rampa_ms"); return; }
    a.ssEn = e != 0; a.ssStart = constrain(s, 0.0f, 100.0f);
    a.ssMs = (uint32_t)constrain(m, 0.0f, 60000.0f); ok();
  } else {
    err("subcomando desconocido");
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
  else if (!strcmp(tok, "ALLOFF")) { safeState(); ok(); }
  else if (!strcmp(tok, "STATUS")) sendStatus();
  else if (!strcmp(tok, "CLEAR")) {
    if (!faultLatched) { Serial.println("I,sin falla"); return; }
    if (lastMmHg >= limitMmHg - 5.0f || lastDcMv < SENSOR_MIN_MV || lastDcMv > SENSOR_MAX_MV) {
      err("la condición de falla sigue presente"); return;
    }
    faultLatched = false; strcpy(faultCode, "OK");
    overCnt = sensCnt = 0;
    valve.bypass = false; if (!VALVE_NO) valve.en = false;
    ok();
  }
  else if (!strcmp(tok, "ZERO")) {
    if (pump.en) { err("apaga la bomba antes de ZERO"); return; }
    float s = 0; for (int i = 0; i < 64; i++) s += readMv(PIN_DC);
    offsetMv = s / 64.0f; prefs.putFloat("off", offsetMv);
    Serial.printf("I,ZERO offset=%.1f mV\n", offsetMv);
  }
  else if (!strcmp(tok, "CAL")) {
    float x; if (!parseF(strtok_r(nullptr, " ,\t", &sv), x) || x < 2.0f || x > 30.0f) { err("CAL 2..30 mV/mmHg"); return; }
    slopeMvPerMmHg = x; prefs.putFloat("slp", x); ok();
  }
  else if (!strcmp(tok, "LIMIT")) {
    float x; if (!parseF(strtok_r(nullptr, " ,\t", &sv), x)) { err("LIMIT x"); return; }
    limitMmHg = constrain(x, 20.0f, LIMIT_MAX_MMHG); prefs.putFloat("lim", limitMmHg); ok();
  }
  else if (!strcmp(tok, "WDT")) {
    float x; if (!parseF(strtok_r(nullptr, " ,\t", &sv), x) || x < 0) { err("WDT ms"); return; }
    linkTimeoutMs = (uint32_t)x; prefs.putUInt("wdt", linkTimeoutMs); ok();
  }
  else err("comando desconocido");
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
  // Primero: gates en bajo, antes de cualquier otra cosa.
  pinMode(PIN_PUMP, OUTPUT);  digitalWrite(PIN_PUMP, LOW);
  pinMode(PIN_VALVE, OUTPUT); digitalWrite(PIN_VALVE, LOW);

  Serial.setRxBufferSize(512);
  Serial.begin(BAUD);

  prefs.begin("bench", false);
  offsetMv       = prefs.getFloat("off", DEFAULT_OFFSET_MV);
  slopeMvPerMmHg = prefs.getFloat("slp", DEFAULT_SLOPE);
  limitMmHg      = prefs.getFloat("lim", DEFAULT_LIMIT_MMHG);
  linkTimeoutMs  = prefs.getUInt("wdt", DEFAULT_WDT_MS);

  analogReadResolution(12);
  analogSetPinAttenuation(PIN_DC, ADC_11db);
  analogSetPinAttenuation(PIN_AC, ADC_11db);

  initAct(pump, 20000);   // bomba: PWM inaudible
  initAct(valve, 100);    // válvula: PWM lento por defecto, ajustable desde la GUI

  lastRxMs = millis();
  nextSampleUs = micros() + SAMPLE_PERIOD_US;
  Serial.println("I,BOOT banco de presion listo");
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
  if (nowMs - lastStatusMs >= 200) { lastStatusMs = nowMs; sendStatus(); }
}