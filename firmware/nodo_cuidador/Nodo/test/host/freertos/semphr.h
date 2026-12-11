#pragma once
#include "FreeRTOS.h"
SemaphoreHandle_t xSemaphoreCreateMutex(); int xSemaphoreTake(SemaphoreHandle_t, TickType_t); void xSemaphoreGive(SemaphoreHandle_t);
