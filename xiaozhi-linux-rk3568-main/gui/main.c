#include "lvgl/lvgl.h"
#include "lvgl/demos/lv_demos.h"

#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>

#include "lv_100ask_xz_ai/lv_100ask_xz_ai.h"
#include "lv_100ask_xz_ai/src/ui_system.h"

/* LVGL v9 tick 回调：返回毫秒时间戳 */
static uint32_t tick_get_cb(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint32_t)(tv.tv_sec * 1000UL + tv.tv_usec / 1000UL);
}

static pthread_mutex_t lvgl_mutex;

static const char *getenv_default(const char *name, const char *dflt)
{
    const char *v = getenv(name);
    return v ? v : dflt;
}

#if LV_USE_LINUX_FBDEV
static int lv_linux_disp_init(void)
{
    const char *device = getenv_default("LV_LINUX_FBDEV_DEVICE", "/dev/fb0");
    printf("GUI_DISP: use fbdev device=%s\n", device);
    fflush(stdout);

    lv_display_t *disp = lv_linux_fbdev_create();
    if (disp == NULL) {
        printf("GUI_DISP_ERROR: lv_linux_fbdev_create failed\n");
        fflush(stdout);
        return -1;
    }

    lv_linux_fbdev_set_file(disp, device);
    return 0;
}
#elif LV_USE_LINUX_DRM
static int lv_linux_disp_init(void)
{
    const char *device = getenv_default("LV_LINUX_DRM_CARD", "/dev/dri/card0");
    printf("GUI_DISP: use drm device=%s\n", device);
    fflush(stdout);

    lv_display_t *disp = lv_linux_drm_create();
    if (disp == NULL) {
        printf("GUI_DISP_ERROR: lv_linux_drm_create failed\n");
        fflush(stdout);
        return -1;
    }

    lv_linux_drm_set_file(disp, device, -1);
    return 0;
}
#elif LV_USE_SDL
static int lv_linux_disp_init(void)
{
    const int width = atoi(getenv("LV_SDL_VIDEO_WIDTH") ? getenv("LV_SDL_VIDEO_WIDTH") : "800");
    const int height = atoi(getenv("LV_SDL_VIDEO_HEIGHT") ? getenv("LV_SDL_VIDEO_HEIGHT") : "480");

    printf("GUI_DISP: use SDL width=%d height=%d\n", width, height);
    fflush(stdout);

    lv_sdl_window_create(width, height);
    return 0;
}
#else
#error Unsupported configuration
#endif

void lvgl_lock(void)
{
    pthread_mutex_lock(&lvgl_mutex);
}

void lvgl_unlock(void)
{
    pthread_mutex_unlock(&lvgl_mutex);
}

int main(void)
{
    printf("GUI_STEP_1: main start\n");
    fflush(stdout);

    pthread_mutex_init(&lvgl_mutex, NULL);

    printf("GUI_STEP_2: before lv_init\n");
    fflush(stdout);

    lv_init();

    lv_tick_set_cb(tick_get_cb);
    printf("GUI_STEP_3: lv_tick_set_cb registered, now=%u ms\n", tick_get_cb());
    fflush(stdout);

    printf("GUI_STEP_4: before display init\n");
    fflush(stdout);

    if (lv_linux_disp_init() != 0) {
        printf("GUI_FATAL: display init failed\n");
        fflush(stdout);
        return -1;
    }

    printf("GUI_STEP_5: after display init\n");
    fflush(stdout);

    printf("GUI_STEP_6: before ui_system_init\n");
    fflush(stdout);

    ui_system_init();

    printf("GUI_STEP_7: after ui_system_init\n");
    fflush(stdout);

    const char *input_dev = getenv_default("LV_INPUT_EVENT", "/dev/input/event2");
    printf("GUI_STEP_8: before lv_evdev_create, input=%s\n", input_dev);
    fflush(stdout);

    lv_indev_t *indev = lv_evdev_create(LV_INDEV_TYPE_POINTER, input_dev);

    printf("GUI_STEP_9: after lv_evdev_create, indev=%p\n", indev);
    fflush(stdout);

    printf("GUI_STEP_10: before lv_100ask_xz_ai_main\n");
    fflush(stdout);

    /* === GUI_LABEL_V10: 业务 UI 恢复，调用真正的小智界面 === */
    printf("GUI_LABEL_V15: freetype + HarmonyOS TTF\n");
    fflush(stdout);

    lv_100ask_xz_ai_main();

    printf("GUI_STEP_11: after lv_100ask_xz_ai_main\n");
    fflush(stdout);

    /* 业务 UI 创建完后，强制刷新一次确保首帧推上去 */
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(NULL);

    uint32_t cnt = 0;

    while (1) {
        lvgl_lock();
        lv_timer_handler();
        lvgl_unlock();

        usleep(5000);

        cnt++;
        if ((cnt % 200) == 0) {
            printf("GUI_LOOP: alive cnt=%u tick=%u ms\n", cnt, tick_get_cb());
            fflush(stdout);
        }
    }

    return 0;
}
