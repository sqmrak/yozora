#pragma once

#include "yozora_core.h"

#ifdef __cplusplus
#include <JavaScriptCore/JavaScript.h>

void yozora_rtc_install(yozora_core*, JSContextRef, const char* origin);
void yozora_rtc_forget(yozora_core*);
bool yozora_rtc_active(yozora_core*);

extern "C" {
#endif

enum {
    YOZORA_RTC_NETWORK,
    YOZORA_RTC_MICROPHONE,
    YOZORA_RTC_CAMERA
};

typedef struct {
    unsigned kind;
    unsigned id;
    char origin[512];
} yozora_rtc_request;

int yozora_rtc_question(yozora_core*, yozora_rtc_request*);
unsigned yozora_rtc_device(yozora_core*, unsigned kind);
void yozora_rtc_push(unsigned id, const void* data, size_t size);
void yozora_rtc_device_failed(unsigned id);
void yozora_rtc_answer(yozora_core*, unsigned id, int allow);

#ifdef __cplusplus
}
#endif
