#include "app.h"

#include <stdio.h>

#include "esp_log.h"
#include "graceloader.h"

static char const TAG[] = "app";

app_state_t app_state = APP_STATE_TITLE;

char const* app_basepath(void) {
    // graceloader mounts the unpacked app here and hands the path to us.
    // NULL only happens if the app somehow runs outside the loader, in which
    // case every asset load simply fails and logs, rather than dereferencing
    // a null pointer into a path.
    char const* base = graceloader_get_install_basepath();
    return base ? base : "/sd/tuxracer";
}

void app_asset_path(char* out, size_t out_len, char const* rel) {
    if (!out || out_len == 0) return;
    int const n = snprintf(out, out_len, "%s/%s", app_basepath(), rel ? rel : "");
    if (n < 0 || (size_t)n >= out_len) {
        ESP_LOGE(TAG, "asset path truncated: %s/%s does not fit in %u bytes",
                 app_basepath(), rel ? rel : "", (unsigned)out_len);
    }
}
