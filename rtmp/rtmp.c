// Copyright 2021 Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "rtmp.h"

static int g_rtmp_enable[3] = {0, 0, 0};
static VideoParam g_video_param;
static pthread_mutex_t g_rtmp_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool g_rtmp_requested = false;
static bool g_rtmp_initialized = false;
static time_t g_rtmp_retry_at = 0;
static int g_rtmp_failures = 0;
static char g_rtmp_url[256] = {0};

int rtmp_request_start(void) {
    const char *marker = strstr(rtmpServerUrl, "{sn}");
    int written;
    if (strncmp(rtmpServerUrl, "rtmp://", 7) != 0 || !devSn[0]) return -1;
    pthread_mutex_lock(&g_rtmp_mutex);
    if (g_rtmp_requested) {
        pthread_mutex_unlock(&g_rtmp_mutex);
        return 0;
    }
    if (marker) {
        written = snprintf(g_rtmp_url, sizeof(g_rtmp_url), "%.*s%s%s",
                           (int)(marker - rtmpServerUrl), rtmpServerUrl, devSn, marker + 4);
    } else {
        written = snprintf(g_rtmp_url, sizeof(g_rtmp_url), "%s", rtmpServerUrl);
    }
    if (written < 0 || written >= (int)sizeof(g_rtmp_url)) {
        pthread_mutex_unlock(&g_rtmp_mutex);
        return -1;
    }
    g_rtmp_requested = true;
    g_rtmp_retry_at = 0;
    pthread_mutex_unlock(&g_rtmp_mutex);
    return 0;
}

void rtmp_request_stop(void) {
    pthread_mutex_lock(&g_rtmp_mutex);
    g_rtmp_requested = false;
    g_rtmp_enable[0] = 0;
    if (g_rtmp_initialized) rkmuxer_deinit(3);
    g_rtmp_initialized = false;
    g_rtmp_failures = 0;
    pthread_mutex_unlock(&g_rtmp_mutex);
}

bool rtmp_is_streaming(void) {
    pthread_mutex_lock(&g_rtmp_mutex);
    bool streaming = g_rtmp_enable[0] != 0;
    pthread_mutex_unlock(&g_rtmp_mutex);
    return streaming;
}

void rtmp_tick(void) {
    pthread_mutex_lock(&g_rtmp_mutex);
    if (g_rtmp_initialized && !g_rtmp_enable[0]) {
        rkmuxer_deinit(3);
        g_rtmp_initialized = false;
    }
    bool retry = g_rtmp_requested && !g_rtmp_initialized &&
                 time(NULL) >= g_rtmp_retry_at;
    pthread_mutex_unlock(&g_rtmp_mutex);
    if (retry) init_rtmp(0);
}

int init_rtmp(int id ) {
    if (id != 0) return -1;
    pthread_mutex_lock(&g_rtmp_mutex);
    if (!g_rtmp_requested || g_rtmp_initialized || !g_rtmp_url[0]) {
        pthread_mutex_unlock(&g_rtmp_mutex);
        return -1;
    }
	RK_LOGI("begin\n");

	// set g_video_param
	memset(&g_video_param, 0, sizeof(g_video_param));
	g_video_param.level = 52;
	g_video_param.width =  mainStreamWidth;
	g_video_param.height = mainStreamHeight;
	g_video_param.bit_rate = 1024 * 1024;
	g_video_param.frame_rate_den = 1 ;
	g_video_param.frame_rate_num = mainStreamFps ;
	memcpy(g_video_param.codec, "H.264", strlen("H.264"));
	g_video_param.profile = 77;//"main"
    //g_video_param.profile = 100;//"high"
	//g_video_param.profile = 66;//"baseline"
	memcpy(g_video_param.format, "NV12", strlen("NV12"));
	// set g_audio_param
	// g_audio_param.channels = rk_param_get_int("audio.0:channels", 2);
	// g_audio_param.sample_rate = rk_param_get_int("audio.0:sample_rate", 16000);
	// g_audio_param.frame_size = rk_param_get_int("audio.0:frame_size", 1024);
	// const char *format = rk_param_get_string("audio.0:format", NULL);
	// if (format)
	// 	memcpy(g_audio_param.format, format, strlen(format));
	// const char *codec = rk_param_get_string("audio.0:encode_type", NULL);
	// if (codec)
	// 	memcpy(g_audio_param.codec, codec, strlen(codec));
	int ret = rkmuxer_init(id + 3, "flv", g_rtmp_url, &g_video_param, NULL);
	if (ret == 0) {
		g_rtmp_enable[id] = 1;
		g_rtmp_initialized = true;
		g_rtmp_failures = 0;
	} else {
		g_rtmp_retry_at = time(NULL) + 10;
		RK_LOGE("RTMP init failed: %d", ret);
	}
	pthread_mutex_unlock(&g_rtmp_mutex);

	return ret;
}

int deinit_rtmp(int id) {
    if (id != 0) return -1;
	RK_LOGI("begin\n");
	pthread_mutex_lock(&g_rtmp_mutex);
	g_rtmp_requested = false;
	g_rtmp_enable[id] = 0;
	if (g_rtmp_initialized) rkmuxer_deinit(id + 3);
	g_rtmp_initialized = false;
	pthread_mutex_unlock(&g_rtmp_mutex);
	RK_LOGI("end\n");

	return 0;
}

int rtmp_write_video_frame(int id, unsigned char *buffer, unsigned int buffer_size,
                              int64_t present_time, int key_frame) {
	int ret = 0;
	pthread_mutex_lock(&g_rtmp_mutex);
	if (g_rtmp_enable[id]) {
		ret = rkmuxer_write_video_frame(id + 3, buffer, buffer_size, present_time, key_frame);
		if (ret == 0) g_rtmp_failures = 0;
		else if (++g_rtmp_failures >= mainStreamFps * 10) {
			RK_LOGE("RTMP send failed; retry in 10 seconds");
			g_rtmp_enable[id] = 0;
			g_rtmp_retry_at = time(NULL) + 10;
		}
	}
	pthread_mutex_unlock(&g_rtmp_mutex);

	return ret;
}

int rtmp_write_audio_frame(int id, unsigned char *buffer, unsigned int buffer_size,
                              int64_t present_time) {
	int ret = 0;
	if (g_rtmp_enable[id]) {
		pthread_mutex_lock(&g_rtmp_mutex);
		ret = rkmuxer_write_audio_frame(id + 3, buffer, buffer_size, present_time);
		pthread_mutex_unlock(&g_rtmp_mutex);
	}
	return ret;
}
