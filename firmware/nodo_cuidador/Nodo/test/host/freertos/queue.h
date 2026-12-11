#pragma once
#include "FreeRTOS.h"
QueueHandle_t xQueueCreate(int,int); int xQueueSend(QueueHandle_t,const void*,TickType_t); int xQueueReceive(QueueHandle_t,void*,TickType_t); void xQueueReset(QueueHandle_t); int uxQueueSpacesAvailable(QueueHandle_t);
