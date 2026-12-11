#pragma once
#include "Arduino.h"
#include <map>
struct Preferences { bool begin(const char*,bool){return true;} void end(){} void clear(); int16_t getShort(const char*k,int16_t d); size_t putShort(const char*k,int16_t v);
 bool dummy; };
