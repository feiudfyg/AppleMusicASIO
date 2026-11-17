#pragma once

#include "common.h"

typedef struct AmbConfig {
    AmbMode mode;
    int log_level;
    BOOL volume_control;
    wchar_t asio_driver[128];
    int asio_buffer_frames;
    int wasapi_buffer_ms;
    BOOL follow_source_rate;
    wchar_t wasapi_device[512];
} AmbConfig;

extern AmbConfig g_cfg;

void Config_Load(void);
BOOL Config_ReloadIfChanged(void);
const char* Config_ModeName(AmbMode mode);
