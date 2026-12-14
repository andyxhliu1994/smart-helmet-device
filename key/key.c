#include "key.h"

const char *device_paths[] = {
    "/dev/input/event0",
    "/dev/input/event2",
    "/dev/input/event3",    
};
#define MAX_DEVICES 5
int fds[MAX_DEVICES];
int num_devices = 0;
int max_fd = -1;
/***************************************** 
录音 
设备 /dev/input/event3 发生事件 -> 类型: 1, 代码: 62, 值: 1
设备 /dev/input/event3 发生事件 -> 类型: 1, 代码: 62, 值: 0
开关机
设备 /dev/input/event0 发生事件 -> 类型: 1, 代码: 116, 值: 1
设备 /dev/input/event0 发生事件 -> 类型: 1, 代码: 116, 值: 0
拍照
设备 /dev/input/event3 发生事件 -> 类型: 1, 代码: 61, 值: 1
设备 /dev/input/event3 发生事件 -> 类型: 1, 代码: 61, 值: 0
音量
设备 /dev/input/event2 发生事件 -> 类型: 1, 代码: 115, 值: 1
设备 /dev/input/event2 发生事件 -> 类型: 1, 代码: 115, 值: 0
sos
设备 /dev/input/event2 发生事件 -> 类型: 1, 代码: 59, 值: 1
设备 /dev/input/event2 发生事件 -> 类型: 1, 代码: 59, 值: 0
灯
设备 /dev/input/event2 发生事件 -> 类型: 1, 代码: 60, 值: 1
设备 /dev/input/event2 发生事件 -> 类型: 1, 代码: 60, 值: 0

**************************************** */
static pthread_mutex_t device_level_lock = PTHREAD_MUTEX_INITIALIZER;
static const char light_pwm_path[] = "/sys/devices/platform/pwm-light/hwmon/hwmon2/pwm1";

struct level_setting {
    const char *name;
    int value;
};

static const struct level_setting light_levels[] = {
    {"off", 0}, {"low", 60}, {"high", 255}
};
static const struct level_setting volume_levels[] = {
    {"low", 20}, {"medium", 50}, {"high", 99}
};
static constexpr int level_count = 3;

static const struct level_setting *levels_for(enum device_level_control control)
{
    return control == DEVICE_LIGHT ? light_levels : volume_levels;
}

static int level_index(enum device_level_control control, const char *level)
{
    if (!level) return -1;
    const struct level_setting *levels = levels_for(control);
    for (int i = 0; i < level_count; ++i)
        if (strcmp(level, levels[i].name) == 0) return i;
    return -1;
}

static int read_level_index(enum device_level_control control)
{
    RK_S32 value = 0;
    if (control == DEVICE_VOLUME) {
        if (RK_MPI_AO_GetVolume(0, &value) != RK_SUCCESS) return -1;
    } else {
        FILE *file = fopen(light_pwm_path, "r");
        if (!file) return -1;
        int result = fscanf(file, "%d", &value);
        fclose(file);
        if (result != 1) return -1;
    }

    const struct level_setting *levels = levels_for(control);
    for (int i = 0; i < level_count; ++i)
        if (value == levels[i].value) return i;
    return -1;
}

static int apply_level(enum device_level_control control, int index)
{
    int value = levels_for(control)[index].value;
    if (control == DEVICE_VOLUME) {
        if (ao_set_other(value) != RK_SUCCESS) return -1;
    } else {
        FILE *file = fopen(light_pwm_path, "w");
        if (!file) return -1;
        int written = fprintf(file, "%d\n", value);
        if (fclose(file) != 0 || written < 0) return -1;
    }
    return read_level_index(control) == index ? 0 : -1;
}

bool device_level_valid(enum device_level_control control, const char *level)
{
    return level_index(control, level) >= 0;
}

int device_level_set(enum device_level_control control, const char *level)
{
    int index = level_index(control, level);
    if (index < 0) return -1;
    pthread_mutex_lock(&device_level_lock);
    int result = apply_level(control, index);
    pthread_mutex_unlock(&device_level_lock);
    return result;
}

const char *device_level_get(enum device_level_control control)
{
    pthread_mutex_lock(&device_level_lock);
    int index = read_level_index(control);
    pthread_mutex_unlock(&device_level_lock);
    return index < 0 ? NULL : levels_for(control)[index].name;
}

static void cycle_device_level(enum device_level_control control, enum snd_id prompt)
{
    pthread_mutex_lock(&device_level_lock);
    int index = read_level_index(control);
    int next = index < 0 ? (control == DEVICE_LIGHT ? 1 : 2) : (index + 1) % level_count;
    int result = apply_level(control, next);
    pthread_mutex_unlock(&device_level_lock);
    if (result == 0) ao_play_snd(prompt);
    else RK_LOGE("device level change failed: control=%d", control);
}

bool powerkey_en = false;

#define PHOTO_LONG_PRESS_MS 1000
#define SOS_LONG_PRESS_MS 2000
#define VIDEO_MAX_DURATION_MS 60000
#define VIDEO_MIN_DURATION_MS 3000

static pthread_mutex_t video_upload_lock = PTHREAD_MUTEX_INITIALIZER;
static bool video_uploading = false;

struct video_upload_job {
    char file_name[128];
    char file_path[256];
};

static long long key_now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static bool video_upload_is_busy(void)
{
    pthread_mutex_lock(&video_upload_lock);
    bool busy = video_uploading;
    pthread_mutex_unlock(&video_upload_lock);
    return busy;
}

static void *video_upload_task(void *arg)
{
    struct video_upload_job *job = (struct video_upload_job *)arg;
    int result = upload_lwsc_with_cmd_id("upload_h264", job->file_name,
                                          job->file_path, NULL);
    if (result == 0) {
        for (int i = 0; i < 60 && lwsc_upload_notice_pending(); i++)
            usleep(100000);
    }
    free(job);
    pthread_mutex_lock(&video_upload_lock);
    video_uploading = false;
    pthread_mutex_unlock(&video_upload_lock);
    return NULL;
}

static void finish_button_video(long long recorded_ms)
{
    if (recorded_ms < VIDEO_MIN_DURATION_MS) {
        discard_file_rec();
        ao_play_snd(SND_REC_VI_TOO_SHORT);
        return;
    }
    struct video_upload_job *job = (struct video_upload_job *)calloc(1, sizeof(*job));
    if (!job) {
        discard_file_rec();
        ao_play_snd(SND_UPLOAD_GENERIC_REJECTED);
        return;
    }
    if (stop_file_rec_local(job->file_name, sizeof(job->file_name),
                            job->file_path, sizeof(job->file_path)) != 0) {
        free(job);
        ao_play_snd(SND_UPLOAD_GENERIC_REJECTED);
        return;
    }
    pthread_mutex_lock(&video_upload_lock);
    video_uploading = true;
    pthread_mutex_unlock(&video_upload_lock);
    pthread_t thread;
    if (pthread_create(&thread, NULL, video_upload_task, job) != 0) {
        pthread_mutex_lock(&video_upload_lock);
        video_uploading = false;
        pthread_mutex_unlock(&video_upload_lock);
        free(job);
        ao_play_snd(SND_UPLOAD_GENERIC_REJECTED);
        return;
    }
    pthread_detach(thread);
    ao_play_snd(SND_REC_VI_E);
}

void *key_event_task(void *arg)
{
    fd_set readfds;
    bool button_pcm_started = false;
    bool button_h264_started = false;
    bool photo_pressed = false;
    bool photo_long_used = false;
    bool sos_pressed = false;
    bool sos_sent = false;
    long long photo_down_ms = 0;
    long long video_start_ms = 0;
    long long sos_down_ms = 0;
    printf("成功监听 %d 个设备，正在等待输入...\n", num_devices);

    while ( !quit ) {

        FD_ZERO(&readfds);
        for (int i = 0; i < num_devices; i++) {
            if (fds[i] >= 0) 
                FD_SET(fds[i], &readfds);
        }
        struct timeval timeout = {.tv_sec = 0, .tv_usec = 100000};
        int activity = select(max_fd + 1, &readfds, NULL, NULL, &timeout);
        if (activity < 0) {
            if (errno == EINTR) continue; // 被信号打断，继续循环
            perror("select 错误");
            break;
        }

        // 4. 检查哪个文件描述符触发了事件
        struct input_event ev;
        for (int i = 0; i < num_devices; i++) {
            if (fds[i] >= 0 && FD_ISSET(fds[i], &readfds)) {
                // 循环读取，直到读完缓冲区中的所有事件
                while (read(fds[i], &ev, sizeof(struct input_event)) > 0) {
                    // 过滤掉多余的同步事件 (EV_SYN) ，只打印有效的输入类型
                    if (ev.type == EV_KEY && (ev.value == 0 || ev.value == 1)) {
                        printf("设备 %s 发生事件 -> 类型: %d, 代码: %d, 值: %d\n", 
                               device_paths[i], ev.type, ev.code, ev.value);

                        if( ev.code == 116 ){ //开关机
                            powerkey_en = (bool)ev.value ;

                        }else if( ev.code == 115  ){//音量
                            if (ev.value == 0) cycle_device_level(DEVICE_VOLUME, SND_SPK_V);
                        }else if( ev.code == 62  ){//录音
                            if( 1 == ev.value ){
                                if (lwsc_platform_recording()) lwsc_interrupt_platform_recording();
                                if (start_file_rec(FILE_AI_PCM) == 0) {
                                    button_pcm_started = true;
                                    ao_play_snd(SND_REC_AI_S);
                                }
                            }else{
                                if (button_pcm_started) {
                                    button_pcm_started = false;
                                    stop_file_rec();
                                    ao_play_snd(SND_REC_AI_E);
                                }
                            }
                        }else if( ev.code == 61  ){//短按拍照，长按录像
                            if (ev.value == 1 && !photo_pressed) {
                                photo_pressed = true;
                                photo_long_used = false;
                                photo_down_ms = key_now_ms();
                            } else if (ev.value == 0 && photo_pressed) {
                                photo_pressed = false;
                                if (button_h264_started) {
                                    button_h264_started = false;
                                    finish_button_video(key_now_ms() - video_start_ms);
                                } else if (!photo_long_used) {
                                    if (lwsc_platform_recording()) lwsc_interrupt_platform_recording();
                                    if (!video_upload_is_busy() && !save_file && !take_photo_one) {
                                        lwsc_interrupt_platform_photo();
                                        take_photo();
                                        ao_play_snd(SND_TAKEPHOTO);
                                    }
                                }
                            }

                        }else if( ev.code == 60  ){//灯
                            if (ev.value == 0) cycle_device_level(DEVICE_LIGHT, SND_LED);
                        }else if( ev.code == 59  ){//长按 SOS，只上报告警
                            if (ev.value == 1 && !sos_pressed) {
                                sos_pressed = true;
                                sos_sent = false;
                                sos_down_ms = key_now_ms();
                            } else if (ev.value == 0) {
                                if (sos_pressed && !sos_sent &&
                                    key_now_ms() - sos_down_ms >= SOS_LONG_PRESS_MS) {
                                    sos_sent = true;
                                    if (lwsc_queue_sos_alert() == 0)
                                        ao_play_snd(SND_SOS_SENDING);
                                    else
                                        ao_play_snd(SND_SOS_FAILED);
                                }
                                sos_pressed = false;
                            }
                        }
                    }
                }
            }
        }
        long long now_ms = key_now_ms();
        if (photo_pressed && !photo_long_used &&
            now_ms - photo_down_ms >= PHOTO_LONG_PRESS_MS) {
            photo_long_used = true;
            if (lwsc_platform_recording()) lwsc_interrupt_platform_recording();
            lwsc_interrupt_platform_photo();
            if (!video_upload_is_busy() && !save_file && !take_photo_one &&
                start_file_rec(FILE_VI_H264) == 0) {
                button_h264_started = true;
                video_start_ms = now_ms;
                ao_play_snd(SND_REC_VI_S);
            }
        }
        if (button_h264_started &&
            now_ms - video_start_ms >= VIDEO_MAX_DURATION_MS) {
            button_h264_started = false;
            finish_button_video(now_ms - video_start_ms);
        }
        if (sos_pressed && !sos_sent &&
            now_ms - sos_down_ms >= SOS_LONG_PRESS_MS) {
            sos_sent = true;
            if (lwsc_queue_sos_alert() == 0)
                ao_play_snd(SND_SOS_SENDING);
            else
                ao_play_snd(SND_SOS_FAILED);
        }
    }
    RK_LOGW("key event task end");
    return NULL;
}

void *power_task(void *arg)
{
    unsigned int key_t = 0;
    while(1){
        sleep(1);
        if( powerkey_en ){
             key_t++;
             if( key_t >= 4 ){
                key_t = 0;
				if (getenv("HELMET_DIAG_STARTUP")) {
					int fd = open("/data/helmet-startup-diag.log", O_WRONLY | O_CREAT | O_APPEND, 0600);
					if (fd >= 0) {
						const char event[] = "poweroff_requested_by_power_key\n";
						write(fd, event, sizeof(event) - 1);
						fsync(fd);
						close(fd);
					}
					/* 诊断期间记录电源键事件，不执行关机，避免误触中断联调。 */
					continue;
				}
                ao_play_snd( SND_POWEROFF );
                RK_LOGW("will poweroff");
                sleep(2);
                system("/sbin/poweroff");
             }
        }else 
            key_t =0;
    }
    return NULL;
}


int init_keys(void)
{
    if( !keyEvent )
        return -1;

    num_devices = sizeof(device_paths) / sizeof(device_paths[0]);
    for (int i = 0; i < num_devices; i++) {
        fds[i] = open(device_paths[i], O_RDONLY | O_NONBLOCK); // 设为非阻塞
        if (fds[i] < 0) {
            perror("无法打开设备");
            continue; // 处理打开失败，可选择跳过或退出
        }
        // 记录最大的文件描述符，select 需要它
        if (fds[i] > max_fd) 
            max_fd = fds[i];
    }

    if (max_fd == -1) {
        printf("没有成功打开的设备，程序退出。\n");
        return 1;
    }
    
    pthread_t key_thread;
    pthread_create(&key_thread, NULL, key_event_task, NULL);
    pthread_detach(key_thread); 

    pthread_t power_thread;
    pthread_create(&power_thread, NULL, power_task, NULL);
    pthread_detach(power_thread);    
    
    return 0;
}


void deinit_keys(void)
{
    if( !keyEvent )
        return;
    //关闭文件描述符
    for (int i = 0; i < num_devices; i++) {
        if (fds[i] >= 0) 
            close(fds[i]);
    }
}
