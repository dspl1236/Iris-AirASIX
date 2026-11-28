#include "util.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static SemaphoreHandle_t s_out;

void util_init(void)
{
    s_out = xSemaphoreCreateRecursiveMutex();
}

int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

void out_lock(void)
{
    xSemaphoreTakeRecursive(s_out, portMAX_DELAY);
}

void out_unlock(void)
{
    fflush(stdout);
    xSemaphoreGiveRecursive(s_out);
}

void json_str(FILE *f, const char *s)
{
    fputc('"', f);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\') {
            fputc('\\', f);
            fputc(*p, f);
        } else if (*p < 0x20 || *p == 0x7f) {
            fprintf(f, "\\u%04x", *p);
        } else {
            fputc(*p, f);
        }
    }
    fputc('"', f);
}
