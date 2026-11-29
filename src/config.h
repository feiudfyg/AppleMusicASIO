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

const AmbConfig* Config_Current(void);
#define g_cfg (*Config_Current())

void Config_Load(void);
void Config_ApplySelection(AmbConfig* cfg, AmbMode ini_mode, BOOL has_registry_mode,
                           AmbMode registry_mode, const wchar_t* registry_device);
BOOL Config_ReloadIfChanged(void);
const char* Config_ModeName(AmbMode mode);
