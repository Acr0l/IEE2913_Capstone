#pragma once
#include <cstdint>
typedef uint32_t TickType_t; typedef int BaseType_t; typedef void* SemaphoreHandle_t; typedef void* QueueHandle_t;
#define pdTRUE 1
#define pdFALSE 0
struct portMUX_TYPE { int x; }; 
#define portMUX_INITIALIZER_UNLOCKED {0}
#define portENTER_CRITICAL(m) (void)(m)
#define portEXIT_CRITICAL(m) (void)(m)
