#ifndef HELMET_RTMP_AVFORMAT_H
#define HELMET_RTMP_AVFORMAT_H

// All calls are serialized by the RTMP state mutex.
int rtmp_avformat_open(const char *url);
void rtmp_avformat_close(void);
int rtmp_avformat_video(const unsigned char *data, unsigned int size,
                        int64_t pts_us, bool key_frame, bool stream_header);
int rtmp_avformat_audio(const unsigned char *data, unsigned int size,
                        int64_t pts_us);

#endif
