#include "alarm_table.h"
#include "shared_state.h"
#include "telemetry_json.h"
#include "test_mode.h"
#include "session_mark.h"
#include "ws_fanout.h"
#include <cstdio>
#include <cstring>
#include <cmath>
static int fails=0;
#define CHECK(c,m) do{ if(!(c)){printf("  FALLA: %s\n",m);fails++;}else printf("  ok: %s\n",m);}while(0)
int main(){
  telemetry_init();
  CHECK(alarm_threshold_known(ALM_TAQUICARDIA)==120,"default de taquicardia al primer arranque (120)");
  CHECK(alarm_find(0x06)==nullptr,"la alarma manual 0x06 (botón del Holter) ya no existe");
  { // Parámetros del Modo Técnico de la sección de presión: misma tabla y mismos valores por defecto que el Holter.
    const AlarmInfo* v=alarm_find(TECH_VALVE_INVERTED); const AlarmInfo* s=alarm_find(TECH_SBP_RATIO_PCT);
    const AlarmInfo* dd=alarm_find(TECH_DBP_RATIO_PCT); const AlarmInfo* z=alarm_find(TECH_CAL_ZERO_MV);
    const AlarmInfo* m=alarm_find(TECH_CAL_SPAN_MV); const AlarmInfo* p=alarm_find(TECH_CAL_SPAN_MMHG);
    const AlarmInfo* n=alarm_find(TECH_NIBP_PERIOD_MIN);
    CHECK(v&&s&&dd&&z&&m&&p&&n && v->param&&s->param&&dd->param&&z->param&&m->param&&p->param&&n->param,"los 7 parámetros técnicos están en la tabla");
    CHECK(alarm_threshold_known(TECH_VALVE_INVERTED)==1 && alarm_threshold_known(TECH_SBP_RATIO_PCT)==70 && alarm_threshold_known(TECH_DBP_RATIO_PCT)==65,
          "por defecto: válvula invertida, umbrales 70 % y 65 %");
    CHECK(alarm_threshold_known(TECH_CAL_ZERO_MV)==80 && alarm_threshold_known(TECH_CAL_SPAN_MV)==350 && alarm_threshold_known(TECH_CAL_SPAN_MMHG)==190,
          "por defecto: 80 mV = 0 mmHg y 350 mV = 190 mmHg");
    CHECK(alarm_threshold_known(TECH_NIBP_PERIOD_MIN)==15,"por defecto: presión de día cada 15 min");
    CHECK(!alarm_find(ALM_FALLA_ACTUADOR)->param && !alarm_find(ALM_TAQUICARDIA)->param,"las alarmas no son parámetros");
    char m2[120];
    CHECK(alarm_threshold_check(TECH_VALVE_INVERTED,0,m2,sizeof m2)==ThrCheck::OK && alarm_threshold_check(TECH_VALVE_INVERTED,2,m2,sizeof m2)==ThrCheck::OUT_OF_RANGE,
          "polaridad: 0 válido, 2 fuera de rango");
    CHECK(alarm_threshold_check(TECH_SBP_RATIO_PCT,55,m2,sizeof m2)==ThrCheck::OK && alarm_threshold_check(TECH_SBP_RATIO_PCT,96,m2,sizeof m2)==ThrCheck::OUT_OF_RANGE &&
          alarm_threshold_check(TECH_DBP_RATIO_PCT,65.5f,m2,sizeof m2)==ThrCheck::NOT_INTEGER,"umbrales oscilométricos: 55 válido, 96 fuera de rango, 65,5 con decimales");
    bool okp=true; for(int g: {5,6,10,12,15,20,30,60}) okp = okp && alarm_threshold_check(TECH_NIBP_PERIOD_MIN,(float)g,m2,sizeof m2)==ThrCheck::OK;
    bool badp=true; for(int g: {4,7,8,9,25,45,61}) badp = badp && alarm_threshold_check(TECH_NIBP_PERIOD_MIN,(float)g,m2,sizeof m2)!=ThrCheck::OK;
    CHECK(okp && badp,"intervalo: solo 5, 6, 10, 12, 15, 20, 30 y 60 min");
    CHECK(alarm_threshold_check(TECH_CAL_ZERO_MV,340,m2,sizeof m2)==ThrCheck::ORDER,"cero en 340 mV con el punto alto en 350: rechazo (menos de 20 mV)");
    CHECK(alarm_threshold_check(TECH_CAL_ZERO_MV,330,m2,sizeof m2)==ThrCheck::OK && alarm_threshold_check(TECH_CAL_ZERO_MV,0,m2,sizeof m2)==ThrCheck::OK,
          "cero en 330 mV y en 0 mV: válidos");
    CHECK(alarm_threshold_check(TECH_CAL_SPAN_MV,90,m2,sizeof m2)==ThrCheck::ORDER && alarm_threshold_check(TECH_CAL_SPAN_MV,100,m2,sizeof m2)==ThrCheck::OK,
          "punto alto: 90 mV con el cero en 80 rechazado, 100 mV válido");
    alarm_threshold_set_known(TECH_CAL_SPAN_MV,1000); alarm_threshold_set_known(TECH_NIBP_PERIOD_MIN,10);
    alarm_table_init();
    CHECK(alarm_threshold_known(TECH_CAL_SPAN_MV)==1000 && alarm_threshold_known(TECH_NIBP_PERIOD_MIN)==10,"los parámetros enviados sobreviven al reinicio del Nodo (NVS)");
    CHECK(alarm_threshold_check(TECH_CAL_ZERO_MV,900,m2,sizeof m2)==ThrCheck::OK,"con el punto alto recordado en 1000 mV, cero en 900: válido");
    alarm_table_reset_known();
    CHECK(alarm_threshold_known(TECH_CAL_SPAN_MV)==350,"Holter distinto: los parámetros vuelven al default"); }
  alarm_threshold_set_known(ALM_TAQUICARDIA,140);
  alarm_table_init();   // simula reinicio del Nodo: se relee la NVS
  CHECK(alarm_threshold_known(ALM_TAQUICARDIA)==140,"el umbral enviado sobrevive al reinicio del Nodo (NVS)");
  char msg[120];
  CHECK(alarm_threshold_check(ALM_BRADICARDIA,90,msg,sizeof msg)==ThrCheck::OK,"bradicardia 90 con taquicardia recordada 140: válido");
  alarm_threshold_set_known(ALM_TAQUICARDIA,70);
  CHECK(alarm_threshold_check(ALM_BRADICARDIA,80,msg,sizeof msg)==ThrCheck::ORDER,"bradicardia 80 con taquicardia recordada 70: rechazo por orden (usa el valor recordado, no el default 120)");
  alarm_threshold_set_known(ALM_TAQUICARDIA,140);
  alarm_table_reset_known();
  CHECK(alarm_threshold_known(ALM_TAQUICARDIA)==120,"Holter distinto: vuelve al default");

  // JSON: bits de presión y huecos por contador del Holter
  Telemetry t = {}; t.connected=true; t.slow_valid=true; t.last_slow_rx_ms=0; t.flags_known=true;
  t.status_flags = SF_SESSION|SF_NIBP_MEASURING; t.sbp=t.dbp=t.map=NAN;
  EcgBatch b; b.count=0; b.gap=false;
  String j = telemetry_to_json(t,b,0);
  CHECK(j.s.find("\"nibp_measuring\":true")!=std::string::npos,"JSON: nibp_measuring true");
  CHECK(j.s.find("\"nibp_last_valid\":false")!=std::string::npos,"JSON: nibp_last_valid false");
  t.flags_known=false; j = telemetry_to_json(t,b,0);
  CHECK(j.s.find("\"nibp_measuring\":null")!=std::string::npos,"JSON: sin flags -> null");
  // Enlace y causa de reinicio
  CHECK(j.s.find("\"rssi\":null")!=std::string::npos && j.s.find("\"reset\":null")!=std::string::npos,
        "JSON: sin RSSI ni causa de reinicio -> null");
  t.rssi_valid=true; t.rssi_dbm=-77; t.link_drops=3; t.reset_known=true; t.reset_kind=RESET_KIND_WATCHDOG; t.reset_detail=4;
  j = telemetry_to_json(t,b,0);
  CHECK(j.s.find("\"rssi\":-77")!=std::string::npos && j.s.find("\"link_drops\":3")!=std::string::npos,
        "JSON: RSSI y caídas del enlace");
  CHECK(j.s.find("\"reset\":{\"kind\":3,\"detail\":4}")!=std::string::npos, "JSON: causa de reinicio (watchdog, hilo SD)");
  t.connected=false; j = telemetry_to_json(t,b,0);
  CHECK(j.s.find("\"rssi\":null")!=std::string::npos && j.s.find("\"reset\":null")!=std::string::npos,
        "JSON: sin enlace -> RSSI y causa null");
  t.connected=true; t.rssi_valid=false; t.reset_known=false;
  CHECK(j.s.find("\"nibp_last\":null")!=std::string::npos && j.s.find("\"nibp_next_s\":null")!=std::string::npos,
        "JSON: Holter sin resultado de presión -> null");
  t.flags_known=true; t.nibp_res_known=true; t.nibp_result=NIBP_RES_SKIPPED; t.nibp_reason=4; t.nibp_seq=7; t.nibp_next_s=95;
  j = telemetry_to_json(t,b,0);
  CHECK(j.s.find("\"nibp_last\":{\"result\":4,\"reason\":4,\"seq\":7}")!=std::string::npos &&
        j.s.find("\"nibp_next_s\":95")!=std::string::npos, "JSON: medición omitida (batería baja) y próxima en 95 s");
  t.nibp_next_s=0xFFFF; j = telemetry_to_json(t,b,0);
  CHECK(j.s.find("\"nibp_next_s\":null")!=std::string::npos, "JSON: próxima desconocida -> null");
  t.nibp_res_known=false; t.flags_known=false;

  uint16_t s[ECG_SAMPLES_PER_PACKET]={0};
  ecg_queue_flush();
  ecg_queue_push(s,50,true,10); ecg_queue_push(s,50,true,11); ecg_batch_drain(b);
  CHECK(b.count==100 && !b.gap,"dos paquetes consecutivos del Holter: sin hueco");
  ecg_queue_push(s,50,true,13); ecg_batch_drain(b);
  CHECK(b.count==50 && b.gap,"salto 11 -> 13 del contador del Holter: hueco");
  ecg_queue_push(s,50,true,14); ecg_batch_drain(b);
  CHECK(!b.gap,"vuelve a ser continuo");
  ecg_queue_push(s,50,false,0); ecg_queue_push(s,50,true,5); ecg_batch_drain(b);
  CHECK(!b.gap,"paquete legado de 100 B no genera huecos falsos por el contador");

  // ---- Modo prueba (src/test_mode.h, PROTOCOLO_VALIDACION.md §8.2) ----
  {
    // Contador de cada paquete del lote, en orden; los paquetes sin contador no entran.
    ecg_queue_flush();
    ecg_queue_push(s,50,true,100); ecg_queue_push(s,50,true,101); ecg_queue_push(s,50,true,103);
    ecg_batch_drain(b);
    CHECK(b.nseq==3 && b.seqs[0]==100 && b.seqs[1]==101 && b.seqs[2]==103 && b.gap, "lote: seqs 100,101,103 en orden (y el hueco)");
    ecg_queue_push(s,50,false,0); ecg_queue_push(s,50,true,7); ecg_batch_drain(b);
    CHECK(b.nseq==1 && b.seqs[0]==7, "paquete legado sin contador: no aparece en seqs");
    for (int i=0;i<12;i++) ecg_queue_push(s,50,true,(uint16_t)(200+i));
    ecg_batch_drain(b);
    CHECK(b.nseq==ECG_BATCH_MAX_PACKETS && b.seqs[0]==200 && b.seqs[7]==207, "lote lleno: 8 seqs (200..207)");
    ecg_batch_drain(b);
    CHECK(b.nseq==4 && b.seqs[0]==208 && b.seqs[3]==211, "el resto sale en el lote siguiente (208..211)");
    ecg_batch_drain(b);
    CHECK(b.nseq==0, "lote vacío: sin seqs");

    // JSON: con el modo apagado, idéntico al de siempre (sin "ecg_seqs"); encendido, "ecg_seqs" AL FINAL.
    ecg_queue_push(s,50,true,300); ecg_queue_push(s,50,true,301); ecg_batch_drain(b);
    Telemetry tt = {}; tt.connected=true; tt.slow_valid=true; tt.flags_known=true; tt.status_flags=SF_SESSION;
    tt.sbp=tt.dbp=tt.map=NAN;
    SyncStatus ss2;
    String off = telemetry_to_json(tt,b,0,&ss2);
    String off2 = telemetry_to_json(tt,b,0,&ss2,false);
    String on  = telemetry_to_json(tt,b,0,&ss2,true);
    CHECK(off.s.find("ecg_seqs")==std::string::npos && off.s==off2.s, "modo apagado: JSON sin ecg_seqs (por defecto y con false)");
    const std::string tail = ",\"ecg_seqs\":[300,301]}";
    CHECK(on.s.size()>tail.size() && on.s.compare(on.s.size()-tail.size(),tail.size(),tail)==0, "modo encendido: termina en \"ecg_seqs\":[300,301]");
    CHECK(on.s.substr(0,on.s.size()-tail.size())+"}"==off.s, "modo encendido: el resto del JSON es idéntico al apagado");

    // Activación por ping y apagado solo a los 10 s.
    TestModeCtl tm;
    CHECK(!tm.active(0) && !tm.active(5000), "sin pings: apagado (aun con millis() pequeño)");
    tm.on_ping(1000);
    CHECK(tm.active(1000) && tm.active(10999), "ping: encendido hasta 10 s después");
    CHECK(!tm.active(11000), "10 s sin pings: apagado");
    tm.on_ping(4294967000u);   // cerca del desborde de millis()
    CHECK(tm.active(4294967000u+5000u) && !tm.active(4294967000u+10000u), "funciona a través del desborde de millis()");

    uint32_t id=0;
    auto P=[&](const char* t){ return test_parse_ping((const uint8_t*)t, strlen(t), &id); };
    CHECK(P("p,1") && id==1, "ping 'p,1'");
    CHECK(P("p,123456789") && id==123456789u, "ping de 9 dígitos");
    CHECK(!P("p,") && !P("p,12a") && !P("P,1,2") && !P("{\"p\":1}") && !P("p,1234567890") && !P("p,-1") && !P("x,1"),
          "no son ping: vacío, letras, pong, JSON, 10 dígitos, signo, otra letra");
    CHECK(!test_parse_ping(nullptr, 3, &id), "puntero nulo");
  }

  // ---- Marcas de sesión por serial (src/session_mark.h, para log_serial.py) ----
  {
    SessionMark sm; SessionMark::Ev ev[2]; uint32_t sid=0; int n;
    n=sm.update(false,false,0,ev,&sid);        CHECK(n==0,"sesión: sin estado conocido no marca nada");
    n=sm.update(true,false,0,ev,&sid);         CHECK(n==0,"sesión: primer estado Reposo no marca");
    n=sm.update(true,true,5,ev,&sid);          CHECK(n==1&&ev[0]==SessionMark::START,"sesión: Reposo -> monitoreo = start");
    n=sm.update(true,true,5,ev,&sid);          CHECK(n==0,"sesión: sigue igual, nada");
    n=sm.update(false,false,0,ev,&sid);        CHECK(n==0,"sesión: corte BLE no es fin de sesión");
    n=sm.update(true,true,5,ev,&sid);          CHECK(n==0,"sesión: reconecta con la misma sesión, nada");
    n=sm.update(true,false,0,ev,&sid);         CHECK(n==1&&ev[0]==SessionMark::STOP&&sid==5,"sesión: monitoreo -> Reposo = stop con el id");
    n=sm.update(true,true,6,ev,&sid);          CHECK(n==1&&ev[0]==SessionMark::START,"sesión: nueva sesión");
    n=sm.update(false,false,0,ev,&sid);
    n=sm.update(true,true,7,ev,&sid);          CHECK(n==2&&ev[0]==SessionMark::STOP&&sid==6&&ev[1]==SessionMark::START,"sesión: cambió de id sin verlo: stop + start");
    SessionMark late;
    n=late.update(true,true,9,ev,&sid);        CHECK(n==1&&ev[0]==SessionMark::START_LATE,"sesión: Nodo reiniciado a mitad de sesión = start late");
    SessionMark z; z.update(true,true,0,ev,&sid);
    n=z.update(true,true,3,ev,&sid);           CHECK(n==0,"sesión: id 0 -> id conocido no es sesión nueva");
  }

  // ---- WebSocket cliente por cliente (src/ws_fanout.h): un cliente atascado no congela a los demás ----
  {
    WsFanout f; bool pr[WS_FANOUT_SLOTS]={}, fu[WS_FANOUT_SLOTS]={}; WsFanout::Act a[WS_FANOUT_SLOTS];
    f.add(1); f.add(2);                       // #1 = pestaña congelada, #2 = la de la prueba (slots 0 y 1)
    pr[0]=pr[1]=true; fu[0]=true; fu[1]=false;
    bool all=f.plan(pr,fu,a);
    CHECK(!all && a[0]==WsFanout::SKIP && a[1]==WsFanout::SEND, "cliente #1 lleno: #2 recibe igual");
    int closeAt=-1;
    for(int c=2;c<=40 && closeAt<0;c++){ f.plan(pr,fu,a); if(a[0]==WsFanout::CLOSE) closeAt=c; if(a[1]!=WsFanout::SEND) fails++; }
    CHECK(closeAt==WS_STALL_CYCLES, "cliente atascado 5 s (25 ciclos): se cierra");
    fu[0]=false; f.plan(pr,fu,a);
    CHECK(a[0]==WsFanout::SEND_GAP, "si se recupera antes del cierre, su primer mensaje marca hueco de ECG");
    f.plan(pr,fu,a); CHECK(a[0]==WsFanout::SEND, "y después vuelve a normal");
    fu[0]=fu[1]=true; all=f.plan(pr,fu,a);
    CHECK(all, "todos llenos: se salta el ciclo sin vaciar el ECG");
    fu[0]=fu[1]=false; f.plan(pr,fu,a);
    CHECK(a[0]==WsFanout::SEND && a[1]==WsFanout::SEND, "todos llenos no pierde nada: sin hueco al recuperarse");
    pr[0]=false; f.plan(pr,fu,a); CHECK(a[0]==WsFanout::NONE, "cliente que ya no está conectado: no se toca");
    f.remove(1); f.add(3); CHECK(f.id[0]==3, "slot liberado al desconectarse y reutilizado");
  }

  // ---- Histórico: reensamblado de tramas y control de pedidos (src/sd_sync.h) ----
  uint8_t fr[SD_FRAME_SIZE]; memset(fr, 0x11, sizeof fr); fr[0]=0xA5;
  uint16_t crc = sd_crc16_ccitt(fr, 510); fr[510]=(uint8_t)crc; fr[511]=(uint8_t)(crc>>8);
  CHECK(sd_frame_ok(fr), "CRC-16/CCITT-FALSE igual al del Holter (sdf_frame_ok)");
  { uint8_t v[9]={'1','2','3','4','5','6','7','8','9'}; CHECK(sd_crc16_ccitt(v,9)==0x29B1, "CRC de referencia '123456789' = 0x29B1"); }
  auto chunk = [&](uint8_t tag, uint32_t frame, uint16_t off, uint16_t n, uint8_t* out, uint32_t rank=SD_SYNC_RANK_NONE)->size_t{
      out[0]=tag; sd_wr32(&out[1],frame); out[5]=(uint8_t)off; out[6]=(uint8_t)(off>>8); sd_wr32(&out[7],rank);
      memcpy(&out[11],&fr[off],n); return (size_t)(11+n); };
  uint8_t c[260]; FrameAssembler fa;
  CHECK(fa.feed(c, chunk(3,42,0,233,c,7))==FrameAssembler::PARTIAL, "fragmento 1/3: parcial");
  CHECK(fa.feed(c, chunk(3,42,233,233,c,7))==FrameAssembler::PARTIAL, "fragmento 2/3: parcial");
  CHECK(fa.feed(c, chunk(3,42,466,46,c,7))==FrameAssembler::COMPLETE && fa.frame==42 && fa.tag==3 && fa.rank==7 && memcmp(fa.buf,fr,512)==0,
        "fragmento 3/3: trama completa e idéntica, con su rango prioritario");
  fa.feed(c, chunk(3,43,0,233,c));
  CHECK(fa.feed(c, chunk(3,43,466,46,c))==FrameAssembler::DISCARDED, "fragmento fuera de orden: se descarta");
  { FrameAssembler fb; uint8_t bad[512]; memcpy(bad, fr, 512); bad[100]^=1;
    auto ch = [&](uint16_t off, uint16_t n)->size_t{ c[0]=1; sd_wr32(&c[1],5); c[5]=(uint8_t)off; c[6]=(uint8_t)(off>>8); sd_wr32(&c[7],SD_SYNC_RANK_NONE); memcpy(&c[11],bad+off,n); return (size_t)(11+n); };
    fb.feed(c,ch(0,233)); fb.feed(c,ch(233,233));
    CHECK(fb.feed(c,ch(466,46))==FrameAssembler::BAD_CRC, "trama con un bit cambiado: CRC inválido"); }

  SyncCtl sc; SyncRequest rq;
  const uint32_t NONE = SD_SYNC_RANK_NONE;
  CHECK(!sc.poll(0,true,1,8,rq), "sin pedido del navegador no se pide nada");
  sc.set_target(1000, 0, 0, 0);
  CHECK(!sc.poll(0,true,1,8,rq), "sin datos del Holter no se pide nada");
  sc.on_holter_info(true, 1000, 0, 20, 0);
  CHECK(!sc.poll(0,true,0,8,rq), "sin clientes WebSocket no se pide nada");
  CHECK(!sc.poll(0,true,1,4,rq), "con la cola hacia el navegador ocupada no se pide");
  CHECK(sc.poll(0,true,1,8,rq) && !rq.prio && rq.start==0 && rq.count==SYNC_BATCH_FRAMES && rq.session==1000, "pide las primeras 8 tramas en orden");
  { uint8_t enc[SD_SYNC_REQ_LEN]; sync_request_encode(rq, enc);
    CHECK(enc[0]==1 && sd_rd32(&enc[1])==1000 && enc[5]==0 && sd_rd32(&enc[6])==0 && enc[10]==8 && enc[11]==0 && enc[12]==rq.tag, "codificación del pedido en orden (op 1, 13 B)"); }
  CHECK(!sc.poll(100,true,1,8,rq), "un solo pedido en vuelo");
  const uint8_t tg = sc.tag;
  CHECK(!sc.accept((uint8_t)(tg-1),0,NONE,10), "trama de un pedido viejo: se descarta");
  CHECK(sc.accept(tg,0,NONE,10) && sc.next==1, "trama 0 aceptada");
  CHECK(!sc.accept(tg,2,NONE,20) && !sc.inflight, "salta de 1 a 2: se pierde una y el pedido se repite ya");
  CHECK(sc.poll(30,true,1,8,rq) && rq.start==1, "nuevo pedido desde la primera faltante");
  for (uint32_t k=1;k<9;k++) sc.accept(sc.tag,k,NONE,40);
  CHECK(sc.next==9 && !sc.inflight, "lote completo: listo para el siguiente");
  CHECK(sc.poll(50,true,1,8,rq) && rq.start==9 && rq.count==8, "segundo lote");
  CHECK(!sc.poll(50+SYNC_STALL_MS-1,true,1,8,rq), "sin avance: espera SYNC_STALL_MS");
  CHECK(sc.poll(50+SYNC_STALL_MS,true,1,8,rq) && rq.start==9, "trabado: se repite desde la primera faltante");
  for (uint32_t k=9;k<17;k++) sc.accept(sc.tag,k,NONE,6000);

  // Aparecen 5 tramas prioritarias (presión/eventos): pasan ANTES que el ECG pendiente.
  sc.on_holter_info(true, 1000, 0, 400, 5);
  CHECK(sc.poll(6000,true,1,8,rq) && rq.prio && rq.start==0 && rq.count==5, "lo prioritario primero, por rango (op 2)");
  { uint8_t enc[SD_SYNC_REQ_LEN]; sync_request_encode(rq, enc); CHECK(enc[0]==2, "codificación del pedido prioritario (op 2)"); }
  CHECK(sc.accept(sc.tag,100,0,6010) && sc.pnext==1 && sc.next==17, "prioritaria rango 0 (trama 100): avanza el cursor prioritario, no el del ECG");
  CHECK(!sc.accept(sc.tag,130,2,6020) && !sc.inflight, "salta del rango 1 al 2: se vuelve a pedir desde el 1");
  CHECK(sc.poll(6030,true,1,8,rq) && rq.prio && rq.start==1 && rq.count==4, "nuevo pedido prioritario desde el rango 1");
  for (uint32_t k=1;k<5;k++) CHECK(sc.accept(sc.tag,100+30*k,k,6040), "prioritaria aceptada");
  CHECK(sc.backlog_prio()==0 && sc.poll(6050,true,1,8,rq) && !rq.prio && rq.start==17, "al día con lo prioritario: sigue el ECG donde iba");
  sc.on_holter_info(true, 1000, 0, 400, 6);
  for (uint32_t k=17;k<25;k++) sc.accept(sc.tag,k,NONE,6060);
  CHECK(sc.poll(6070,true,1,8,rq) && rq.prio && rq.start==5 && rq.count==1, "una prioritaria nueva interrumpe la copia del ECG entre lotes");
  sc.accept(sc.tag,390,5,6080);
  sc.on_holter_info(true, 1000, 0, 25, 6);
  sc.set_target(1000, 0, 25, 6); sc.on_holter_info(true,1000,0,25,6);
  CHECK(sc.backlog()==0 && sc.backlog_prio()==0 && !sc.poll(6200,true,1,8,rq), "al día: nada más que pedir");
  sc.on_holter_info(true, 1000, 0, 30, 6);
  CHECK(sc.backlog()==5, "el Holter escribió 5 más");
  sc.on_holter_info(true, 2000, 0, 30, 6);
  CHECK(sc.backlog()==0 && sc.backlog_prio()==0 && !sc.poll(7000,true,1,8,rq), "el Holter cambió de sesión: no se pide de otro archivo");

  // JSON del histórico
  t = Telemetry{}; t.connected=true; t.slow_valid=true; t.flags_known=true; t.status_flags=SF_SESSION;
  t.sd_known=true; t.sd_session=1792216800u; t.sd_file=1; t.sd_frames=1234; t.sbp=t.dbp=t.map=NAN;
  t.sd_prio_known=true; t.sd_prio=40; t.sd_prio_over=false;
  SyncStatus ss; ss.target=true; ss.session=1792216800u; ss.file=1; ss.next=1200; ss.pnext=38; ss.active=true; ss.bps=5120;
  j = telemetry_to_json(t,b,0,&ss);
  CHECK(j.s.find("\"sd_session\":1792216800")!=std::string::npos && j.s.find("\"sd_frames\":1234")!=std::string::npos, "JSON: archivo de la SD y tramas escritas");
  CHECK(j.s.find("\"next\":1200")!=std::string::npos && j.s.find("\"pnext\":38")!=std::string::npos && j.s.find("\"bps\":5120")!=std::string::npos, "JSON: estado del retransmisor (ambos cursores)");
  CHECK(j.s.find("\"sd_prio\":40")!=std::string::npos && j.s.find("\"sd_prio_over\":false")!=std::string::npos, "JSON: índice prioritario del Holter");
  CHECK(j.s.find("\"sd_erase\":null")!=std::string::npos, "JSON: sin dato del borrado de la SD -> null");
  t.sd_erase_known=true; t.sd_erase_state=SD_ERASE_OK; t.sd_erase_files=7; j = telemetry_to_json(t,b,0);
  CHECK(j.s.find("\"sd_erase\":{\"state\":\"ok\",\"files\":7}")!=std::string::npos, "JSON: resultado del borrado de la SD");
  t.sd_erase_state=SD_ERASE_RUNNING; j = telemetry_to_json(t,b,0);
  CHECK(j.s.find("\"state\":\"running\"")!=std::string::npos, "JSON: borrado en curso");
  t.sd_known=false; j = telemetry_to_json(t,b,0);
  CHECK(j.s.find("\"sd_session\":null")!=std::string::npos && j.s.find("\"sync\"")==std::string::npos, "JSON: sin dato del histórico -> null, sin \"sync\"");

  printf(fails?"nodo: %d FALLAS\n":"nodo: OK\n",fails); return fails?1:0;
}
