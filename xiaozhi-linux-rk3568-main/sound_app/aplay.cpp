// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (c) 2008-2023 100askTeam : Dongshan WEI <weidongshan@100ask.net> 
 * Discourse:  https://forums.100ask.net
 */
 
/*  Copyright (C) 2008-2023 深圳百问网科技有限公司
 *  All rights reserved
 *
 * 免责声明: 百问网编写的文档, 仅供学员学习使用, 可以转发或引用(请保留作者信息),禁止用于商业用途！
 * 免责声明: 百问网编写的程序, 用于商业用途请遵循GPL许可, 百问网不承担任何后果！
 * 
 * 本程序遵循GPL V3协议, 请遵循协议
 * 百问网学习平台   : https://www.100ask.net
 * 百问网交流社区   : https://forums.100ask.net
 * 百问网官方B站    : https://space.bilibili.com/275908810
 * 本程序所用开发板 : Linux开发板
 * 百问网官方淘宝   : https://100ask.taobao.com
 * 联系我们(E-mail) : weidongshan@100ask.net
 *
 *          版权所有，盗版必究。
 *  
 * 修改历史     版本号           作者        修改内容
 *-----------------------------------------------------
 * 2025.03.20      v01         百问科技      创建文件
 *-----------------------------------------------------
 */
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <alsa/asoundlib.h>
#include <pthread.h>

#include "aplay.h"

static audio_play_callback_t g_callback = NULL;
static void *g_user_data = NULL;

static unsigned int g_actual_play_sample_rate;
static unsigned int g_actual_play_channels;
static snd_pcm_format_t g_actual_play_format;

/**
 * 获取实际播放设置
 * 
 * 此函数用于获取当前音频播放的实际设置，包括采样率、声道数和数据格式这些设置信息
 * 通过引用参数传递给调用者
 * 
 * @param sample_rate 指向存储实际采样率的无符号整数变量的指针
 * @param channels 指向存储实际声道数的无符号整数变量的指针
 * @param format 指向存储实际音频数据格式的变量的指针
 */
void get_actual_play_settings(unsigned int *sample_rate, unsigned int *channels, snd_pcm_format_t *format) {
    // 将全局变量g_actual_play_sample_rate的值赋给sample_rate指向的变量
    *sample_rate = g_actual_play_sample_rate;
    
    // 将全局变量g_actual_play_channels的值赋给channels指向的变量
    *channels = g_actual_play_channels;
    
    // 将全局变量g_actual_play_format的值赋给format指向的变量
    *format = g_actual_play_format;
}

// Function to open PCM device for recording
int open_play(const char *device, unsigned int sample_rate, unsigned int channels, snd_pcm_format_t format, unsigned int *actual_sample_rate, unsigned int *actual_channels, snd_pcm_format_t *actual_format, snd_pcm_t **pcm_handle) {
    snd_pcm_hw_params_t *hw_params = NULL;
    int rc;

    // Open PCM device for recording
    rc = snd_pcm_open(pcm_handle, device, SND_PCM_STREAM_PLAYBACK, 0);
    if (rc < 0) {
        fprintf(stderr, "Failed to open PCM device: %s\n", snd_strerror(rc));
        return 1;
    }

    // Allocate and initialize hardware parameters structure
    snd_pcm_hw_params_alloca(&hw_params);
    snd_pcm_hw_params_any(*pcm_handle, hw_params);

    // Set hardware parameters
    rc = snd_pcm_hw_params_set_access(*pcm_handle, hw_params, SND_PCM_ACCESS_RW_INTERLEAVED);
    rc |= snd_pcm_hw_params_set_format(*pcm_handle, hw_params, format);
    rc |= snd_pcm_hw_params_set_channels(*pcm_handle, hw_params, channels);
    rc |= snd_pcm_hw_params_set_rate_near(*pcm_handle, hw_params, &sample_rate, 0);
    if (rc < 0) {
        fprintf(stderr, "Failed to set parameters: %s\n", snd_strerror(rc));
        snd_pcm_close(*pcm_handle);
        *pcm_handle = NULL;
        return 1;
    }

    // Apply hardware parameters
    rc = snd_pcm_hw_params(*pcm_handle, hw_params);
    if (rc < 0) {
        fprintf(stderr, "Failed to apply parameters for play: %s, sample_rate = %d, channels = %d, format = %d\n", snd_strerror(rc), sample_rate, channels, format);
        snd_pcm_close(*pcm_handle);
        *pcm_handle = NULL;
        return 1;
    }

    // Retrieve and display audio parameters
    snd_pcm_uframes_t frames;
    snd_pcm_hw_params_get_period_size(hw_params, &frames, 0);
    snd_pcm_hw_params_get_rate(hw_params, &sample_rate, 0);
    snd_pcm_hw_params_get_channels(hw_params, &channels);
    snd_pcm_hw_params_get_format(hw_params, &format);

    // Set output parameters
    if (actual_sample_rate) *actual_sample_rate = sample_rate;
    if (actual_channels) *actual_channels = channels;
    if (actual_format) *actual_format = format;

    return 0;
}

// Audio recording module

static const char *audio_env_or_default(const char *name, const char *fallback)
{
    const char *value = getenv(name);
    return (value && value[0]) ? value : fallback;
}

static FILE *open_aplay_pipe(void)
{
    const char *playback_device = audio_env_or_default("XIAOZHI_PLAYBACK_DEVICE", "plughw:3,0");
    const char *start_delay = audio_env_or_default("XIAOZHI_APLAY_START_DELAY", "1");
    const char *buffer_size = audio_env_or_default("XIAOZHI_APLAY_BUFFER_SIZE", "1024");
    const char *period_size = audio_env_or_default("XIAOZHI_APLAY_PERIOD_SIZE", "256");
    char cmd[512];

    snprintf(cmd, sizeof(cmd),
             "aplay -q -D %s --start-delay=%s --buffer-size=%s --period-size=%s -t raw -f S16_LE -r 16000 -c 1 -",
             playback_device, start_delay, buffer_size, period_size);

    printf("PLAY_LAZY: open aplay pipe\n");
    fflush(stdout);
    fprintf(stderr, "PLAY_APLAY: %s\n", cmd);
    return popen(cmd, "w");
}


void* play_audio_thread(void* arg) {
    const int sample_rate = 16000;
    const int channels = 1;
    const int frame_size = 2;
    const int frames = 960;
    const int request_size = frames * frame_size * channels;

    unsigned char *buffer = (unsigned char *)malloc(request_size);
    if (!buffer) {
        fprintf(stderr, "PLAY_LAZY: malloc failed\n");
        return (void*)-1;
    }

    // lazy pipe 模式不再调用 open_play()，所以必须手动设置实际播放参数，
    // 否则 sound_app.cpp 里的 get_actual_play_settings() 会拿到 0，导致 Opus decoder 初始化失败。
    g_actual_play_sample_rate = sample_rate;
    g_actual_play_channels = channels;
    g_actual_play_format = SND_PCM_FORMAT_S16_LE;

    printf("Playing thread started in lazy pipe mode: rate=%d, channels=%d, request_size=%d\n",
           sample_rate, channels, request_size);
    fflush(stdout);

    FILE *pipe = open_aplay_pipe();

    if (pipe) {

        memset(buffer, 0, request_size);

        size_t warmup_written = fwrite(buffer, 1, request_size, pipe);

        fflush(pipe);

        printf("PLAY_WARMUP: written=%zu, bytes=%d\\n", warmup_written, request_size);

        fflush(stdout);

    } else {

        fprintf(stderr, "PLAY_LAZY: failed to pre-open aplay pipe\\n");

    }

    int empty_count = 0;

    while (1) {
        int read_size = 0;

        if (g_callback) {
            read_size = g_callback(buffer, request_size);
        }

        if (read_size <= 0) {
            if (pipe) {
                empty_count++;
                if (empty_count > 50) {
                    printf("PLAY_LAZY: close aplay pipe after idle\n");
                    fflush(stdout);
                    pclose(pipe);
                    pipe = NULL;
                    empty_count = 0;
                }
            }
            usleep(10000);
            continue;
        }

        empty_count = 0;

        int16_t *samples = (int16_t *)buffer;
        int sample_count = read_size / 2;
        int max_abs = 0;

        for (int i = 0; i < sample_count; ++i) {
            int v = samples[i];
            if (v < 0) v = -v;
            if (v > max_abs) max_abs = v;
        }

        if (!pipe) {
            printf("PLAY_LAZY: open aplay pipe\n");
            fflush(stdout);
            fprintf(stderr, "PLAY_PLUGHW_V2: open aplay -D plughw:3,0 --start-delay=1 buf=1024 period=256\n");
            pipe = popen("aplay -q -D plughw:3,0 --start-delay=1 --buffer-size=1024 --period-size=256 -t raw -f S16_LE -r 16000 -c 1 -", "w");
            if (!pipe) {
                fprintf(stderr, "PLAY_LAZY: failed to start aplay pipe\n");
                usleep(10000);
                continue;
            }
        }

        size_t written = fwrite(buffer, 1, read_size, pipe);
        fflush(pipe);

        printf("PLAY_LAZY: read_size=%d, written=%zu, max_abs=%d\n",
               read_size, written, max_abs);
        fflush(stdout);
    }

    if (pipe) {
        pclose(pipe);
    }

    free(buffer);
    return NULL;
}

/**
 * 创建播放音频的线程
 * 
 * @param cb 音频回调函数指针，用于播放音频数据
 * @param user_data 用户数据，将传递给回调函数
 * 
 * 此函数负责创建一个用于播放音频的线程它接受一个音频回调函数和一组用户数据作为参数
 * 当线程创建成功时，返回0；如果创建失败，则返回-1
 * 返回线程ID或NULL
 */
pthread_t create_play_thread(audio_play_callback_t cb, void *user_data) {
    // 保存用户数据和回调函数指针到全局变量
    g_user_data = user_data;
    g_callback = cb;

    pthread_t play_thread;
    int err = pthread_create(&play_thread, NULL, play_audio_thread, NULL);
    // 尝试创建录音线程
    if (err) {
        // 如果创建失败，打印错误信息并返回错误代码
        fprintf(stderr, "Failed to create playing thread\n");
        return (pthread_t)0;
    }
    // 如果线程成功创建，返回成功代码
    return play_thread;
}

int aplay_main() {
    // Create a thread for recording
    pthread_t play_thread;
    if (pthread_create(&play_thread, NULL, play_audio_thread, NULL) != 0) {
        fprintf(stderr, "Failed to create playing thread\n");
        return 1;
    }

    // Wait for the recording thread to finish
    pthread_join(play_thread, NULL);

    return 0;
}
