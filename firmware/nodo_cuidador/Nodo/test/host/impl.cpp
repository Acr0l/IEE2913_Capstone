#include "Arduino.h"
#include "Preferences.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include <map>
#include <string>
#include <vector>
SerialT Serial; EspT ESP;
uint32_t millis(){return 0;} void delay(uint32_t){}
static std::map<std::string,int16_t> nvs;
void Preferences::clear(){nvs.clear();}
int16_t Preferences::getShort(const char*k,int16_t d){auto i=nvs.find(k);return i==nvs.end()?d:i->second;}
size_t Preferences::putShort(const char*k,int16_t v){nvs[k]=v;return 2;}
SemaphoreHandle_t xSemaphoreCreateMutex(){return (void*)1;} int xSemaphoreTake(SemaphoreHandle_t,TickType_t){return 1;} void xSemaphoreGive(SemaphoreHandle_t){}
// Colas simuladas: cada xQueueCreate entrega una cola propia con su tamaño de ítem y capacidad.
struct HostQ { int len; int sz; std::vector<std::vector<char>> items; };
static std::vector<HostQ*> qs;
QueueHandle_t xQueueCreate(int len,int sz){ HostQ* h=new HostQ{len,sz,{}}; qs.push_back(h); return (void*)h; }
int xQueueSend(QueueHandle_t qh,const void*p,TickType_t){ HostQ* h=(HostQ*)qh; if((int)h->items.size()>=h->len) return 0; h->items.emplace_back((const char*)p,(const char*)p+h->sz); return 1;}
int xQueueReceive(QueueHandle_t qh,void*p,TickType_t){ HostQ* h=(HostQ*)qh; if(h->items.empty()) return 0; memcpy(p,h->items.front().data(),h->sz); h->items.erase(h->items.begin()); return 1;}
void xQueueReset(QueueHandle_t qh){ ((HostQ*)qh)->items.clear(); }
int uxQueueSpacesAvailable(QueueHandle_t qh){ HostQ* h=(HostQ*)qh; return h->len-(int)h->items.size(); }
