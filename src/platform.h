#ifndef PLATFORM_H
#define PLATFORM_H

#include <stddef.h>
#include <stdint.h>
#include <string>

int64_t     mono_ms();                              // монотонные часы, мс
void        sleep_ms(int ms);                       // пауза
long        my_pid();                               // свой PID
void        format_time(char *buf, size_t size);    // "2026-12-01 23:50:01.123"
std::string self_path();                            // путь к своему exe

#endif