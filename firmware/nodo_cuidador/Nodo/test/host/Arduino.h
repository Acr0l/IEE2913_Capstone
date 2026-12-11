#pragma once
#include <string>
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cmath>
#include "freertos/FreeRTOS.h"
struct String { std::string s; String(){} String(const char* c):s(c){} size_t length() const {return s.size();} const char* c_str() const {return s.c_str();} void reserve(size_t){} String& operator+=(const char*c){s+=c;return *this;} String& operator+=(const String&o){s+=o.s;return *this;} bool equalsIgnoreCase(const String&o) const {return strcasecmp(s.c_str(),o.s.c_str())==0;} size_t write(uint8_t c){s.push_back((char)c);return 1;} size_t write(const uint8_t*b,size_t n){s.append((const char*)b,n);return n;} };
struct SerialT { void println(const char*c=""){puts(c);} void printf(const char*f,...){} void print(const char*){} template<class T> void println(T){} } ;
extern SerialT Serial;
uint32_t millis(); void delay(uint32_t);
struct EspT { void restart(){} }; extern EspT ESP;
#define pdMS_TO_TICKS(x) (x)
