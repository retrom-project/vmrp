#include <emscripten.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../header/bridge.h"
#include "../../header/memory.h"
#include "../../header/network.h"
#include "../../header/vmrp.h"

#include "retrom_accel.h"

static uint32_t g_framebuffer[SCREEN_WIDTH * SCREEN_HEIGHT];
static int32_t g_screen_w = SCREEN_WIDTH;
static int32_t g_screen_h = SCREEN_HEIGHT;
static uint32_t g_frame_seq = 0;
static int32_t g_exit_requested = 0;
static char g_fatal_error[256] = {0};
static char *g_edit_text = NULL;
static bool g_running = false;

EM_JS(void, js_retrom_timer_start, (int32_t ms), {
    if (Module.retromHost && Module.retromHost.timerStart) {
        Module.retromHost.timerStart(ms);
    }
});

EM_JS(void, js_retrom_timer_stop, (void), {
    if (Module.retromHost && Module.retromHost.timerStop) {
        Module.retromHost.timerStop();
    }
});

EM_JS(void, js_retrom_on_exit, (void), {
    if (Module.retromHost && Module.retromHost.onExit) {
        Module.retromHost.onExit();
    }
});

EM_JS(void, js_retrom_on_fatal, (const char *msg), {
    if (Module.retromHost && Module.retromHost.onFatal) {
        Module.retromHost.onFatal(msg);
    }
});

static inline uint32_t rgb565_to_rgba8888(uint16_t color) {
    uint32_t r5 = (color >> 11) & 0x1F;
    uint32_t g6 = (color >> 5) & 0x3F;
    uint32_t b5 = color & 0x1F;
    uint32_t r = (r5 << 3) | (r5 >> 2);
    uint32_t g = (g6 << 2) | (g6 >> 4);
    uint32_t b = (b5 << 3) | (b5 >> 2);
    return 0xFF000000u | (b << 16) | (g << 8) | r;
}

void retrom_set_screen_size(int32_t w, int32_t h) {
    if (w <= 0 || h <= 0 || (int64_t)w * (int64_t)h > SCREEN_WIDTH * SCREEN_HEIGHT) {
        return;
    }
    if (g_screen_w != w || g_screen_h != h) {
        g_screen_w = w;
        g_screen_h = h;
        for (int i = 0; i < w * h; i++) {
            g_framebuffer[i] = 0xFF000000u;
        }
        g_frame_seq++;
    }
}

int32_t retrom_get_screen_width(void) {
    return g_screen_w;
}

int32_t retrom_get_screen_height(void) {
    return g_screen_h;
}

void guiDrawBitmap(uint16_t *bmp, int32_t x, int32_t y, int32_t w, int32_t h) {
    if (!bmp || w <= 0 || h <= 0) {
        return;
    }
    int32_t sw = g_screen_w;
    int32_t sh = g_screen_h;
    for (int32_t j = 0; j < h; j++) {
        int32_t yy = y + j;
        if (yy < 0 || yy >= sh) {
            continue;
        }
        uint32_t rowOffset = (uint32_t)yy * (uint32_t)sw;
        for (int32_t i = 0; i < w; i++) {
            int32_t xx = x + i;
            if (xx < 0 || xx >= sw) {
                continue;
            }
            uint32_t idx = rowOffset + (uint32_t)xx;
            g_framebuffer[idx] = rgb565_to_rgba8888(bmp[idx]);
        }
    }
    g_frame_seq++;
}

int32_t timerStart(uint16_t t) {
    if (!g_running || g_exit_requested) {
        return MR_SUCCESS;
    }
    js_retrom_timer_start((int32_t)t);
    return MR_SUCCESS;
}

int32_t timerStop(void) {
    js_retrom_timer_stop();
    return MR_SUCCESS;
}

int32_t editCreate(const char *title, const char *text, int32_t type, int32_t max_size) {
    (void)title;
    (void)text;
    (void)type;
    (void)max_size;
    return MR_FAILED;
}

int32 editRelease(int32 edit) {
    (void)edit;
    if (g_edit_text != NULL) {
        my_freeExt(g_edit_text);
        g_edit_text = NULL;
    }
    return MR_SUCCESS;
}

char *editGetText(int32 edit) {
    (void)edit;
    return g_edit_text;
}

void retrom_on_exit_requested(void) {
    if (!g_exit_requested) {
        g_exit_requested = 1;
        g_running = false;
        js_retrom_timer_stop();
        js_retrom_on_exit();
    }
}

void retrom_on_fatal_error(const char *msg) {
    if (msg && msg[0]) {
        snprintf(g_fatal_error, sizeof(g_fatal_error), "%s", msg);
    } else {
        snprintf(g_fatal_error, sizeof(g_fatal_error), "VMRP_FATAL_ERROR");
    }
    g_running = false;
    js_retrom_timer_stop();
    js_retrom_on_fatal(g_fatal_error);
}

// Offline network stubs (browser core never opens raw sockets).
int32 my_initNetwork(uc_engine *uc, MR_INIT_NETWORK_CB cb, const char *mode, void *userData) {
    (void)uc; (void)cb; (void)mode; (void)userData;
    return MR_FAILED;
}
int32 my_getHostByName(uc_engine *uc, const char *name, MR_GET_HOST_CB cb, void *userData) {
    (void)uc; (void)name; (void)cb; (void)userData;
    return MR_FAILED;
}
int32 my_closeNetwork(void) { return MR_SUCCESS; }
int32 my_socket(int32 type, int32 protocol) {
    (void)type; (void)protocol;
    return MR_FAILED;
}
int32 my_connect(int32 s, int32 ip, uint16 port, int32 type) {
    (void)s; (void)ip; (void)port; (void)type;
    return MR_FAILED;
}
int32 my_getSocketState(int32 s) { (void)s; return MR_FAILED; }
int32 my_closeSocket(int32 s) { (void)s; return MR_SUCCESS; }
int32 my_recv(int32 s, char *buf, int len) {
    (void)s; (void)buf; (void)len;
    return MR_FAILED;
}
int32 my_send(int32 s, const char *buf, int len) {
    (void)s; (void)buf; (void)len;
    return MR_FAILED;
}
int32 my_recvfrom(int32 s, char *buf, int len, int32 *ip, uint16 *port) {
    (void)s; (void)buf; (void)len; (void)ip; (void)port;
    return MR_FAILED;
}
int32 my_sendto(int32 s, const char *buf, int len, int32 ip, uint16 port) {
    (void)s; (void)buf; (void)len; (void)ip; (void)port;
    return MR_FAILED;
}

EMSCRIPTEN_KEEPALIVE
void retrom_set_heap_kb(int32_t heap_kb) {
    bridge_set_heap_kb(heap_kb > 0 ? (uint32_t)heap_kb : 4096u);
}

EMSCRIPTEN_KEEPALIVE
int32_t retrom_init(const char *mrp_filename, const char *ext_name) {
    g_exit_requested = 0;
    g_fatal_error[0] = '\0';
    g_screen_w = SCREEN_WIDTH;
    g_screen_h = SCREEN_HEIGHT;
    g_frame_seq = 0;
    g_edit_text = NULL;
    for (int i = 0; i < SCREEN_WIDTH * SCREEN_HEIGHT; i++) {
        g_framebuffer[i] = 0xFF000000u;
    }
    g_running = true;
    int ret = startVmrpWithGame(mrp_filename, ext_name);
    if (ret != MR_SUCCESS) {
        g_running = false;
        js_retrom_timer_stop();
        return -1;
    }
    return 0;
}

EMSCRIPTEN_KEEPALIVE
void retrom_shutdown(void) {
    g_running = false;
    js_retrom_timer_stop();
    g_edit_text = NULL;
    g_screen_w = SCREEN_WIDTH;
    g_screen_h = SCREEN_HEIGHT;
    bridge_set_heap_kb(4096u);
    stopVmrp();
}

EMSCRIPTEN_KEEPALIVE
int32_t retrom_event(int32_t code, int32_t p0, int32_t p1) {
    if (!g_running || g_exit_requested || g_fatal_error[0] != '\0') {
        return MR_FAILED;
    }
    return event(code, p0, p1);
}

EMSCRIPTEN_KEEPALIVE
int32_t retrom_timer_fire(void) {
    if (!g_running || g_exit_requested || g_fatal_error[0] != '\0') {
        return MR_FAILED;
    }
    return timer();
}

EMSCRIPTEN_KEEPALIVE
int32_t retrom_set_edit_text(const uint8_t *ucs2be_bytes, int32_t byte_len) {
    if (!g_running) {
        return MR_FAILED;
    }
    if (g_edit_text != NULL) {
        my_freeExt(g_edit_text);
        g_edit_text = NULL;
    }
    if (byte_len < 0) {
        byte_len = 0;
    }
    g_edit_text = (char *)my_mallocExt((uint32)(byte_len + 2));
    if (g_edit_text == NULL) {
        return MR_FAILED;
    }
    if (byte_len > 0 && ucs2be_bytes != NULL) {
        memcpy(g_edit_text, ucs2be_bytes, (size_t)byte_len);
    }
    g_edit_text[byte_len] = '\0';
    g_edit_text[byte_len + 1] = '\0';
    return MR_SUCCESS;
}

EMSCRIPTEN_KEEPALIVE
int32_t retrom_width(void) {
    return g_screen_w;
}

EMSCRIPTEN_KEEPALIVE
int32_t retrom_height(void) {
    return g_screen_h;
}

EMSCRIPTEN_KEEPALIVE
uint32_t *retrom_pixels(void) {
    return g_framebuffer;
}

EMSCRIPTEN_KEEPALIVE
uint32_t retrom_frame_seq(void) {
    return g_frame_seq;
}

EMSCRIPTEN_KEEPALIVE
int32_t retrom_get_exit_requested(void) {
    return g_exit_requested;
}

EMSCRIPTEN_KEEPALIVE
const char *retrom_get_fatal_error(void) {
    return g_fatal_error;
}
