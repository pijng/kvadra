/*
 * Installed apps: WebAssembly modules in /storage/apps/<id>/ (app.wasm + app.json), run by WAMR
 * against the same C API as the built-in apps (os.h), exported to them as "env" imports.
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Scan /storage/apps and register every valid app (os_config_t.storage_ready) */
void wasm_apps_load(void);

#ifdef __cplusplus
}
#endif
