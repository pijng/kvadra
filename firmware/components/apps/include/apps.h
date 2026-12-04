/* Built-in (system) apps, written against the same os.h API as loadable apps. */
#pragma once

#include "os.h"

extern const os_app_t app_launcher;  /* home: clock and app tiles */
extern const os_app_t app_settings;  /* brightness, Wi-Fi, Bluetooth, System status */
extern const os_app_t app_kvadra;    /* voice assistant: the face the wake word opens */
