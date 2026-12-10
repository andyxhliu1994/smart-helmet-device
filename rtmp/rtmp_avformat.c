#ifdef HELMET_RTMP_AVFORMAT

#include "common.h"
#include "rtmp_avformat.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/mem.h>
#include <libavutil/time.h>
#include <libswresample/swresample.h>
}

static AVFormatContext *output;
static AVStream *video;
static AVStream *audio;
static AVCodecContext *audio_encoder;
static SwrContext *resampler;
static int64_t audio_samples_written;
static bool header_written;
static int64_t first_video_pts;
static int64_t io_deadline;
static const AVRational microseconds = {1, 1000000};

static int io_expired(void *opaque)
{
    (void)opaque;
    return av_gettime_relative() >= io_deadline;
}

static void set_io_deadline(void)
{
    io_deadline = av_gettime_relative() + 2000000;
}

void rtmp_avformat_close(void)
{
    avcodec_free_context(&audio_encoder);
    swr_free(&resampler);
    if (!output) return;
    set_io_deadline();
    avio_closep(&output->pb);
    avformat_free_context(output);
    output = NULL;
    video = NULL;
    audio = NULL;
    header_written = false;
}

int rtmp_avformat_open(const char *url)
{
    int ret = avformat_alloc_output_context2(&output, NULL, "flv", url);
    if (ret < 0) return ret;
    video = avformat_new_stream(output, NULL);
    audio = avformat_new_stream(output, NULL);
    if (!video || !audio) {
        rtmp_avformat_close();
        return AVERROR(ENOMEM);
    }

    video->time_base = microseconds;
    video->avg_frame_rate = av_make_q(mainStreamFps, 1);
    video->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    video->codecpar->codec_id = AV_CODEC_ID_H264;
    video->codecpar->width = mainStreamWidth;
    video->codecpar->height = mainStreamHeight;

    audio->time_base = microseconds;
    audio->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    audio->codecpar->codec_id = AV_CODEC_ID_PCM_ALAW;
    audio->codecpar->sample_rate = 8000;
    av_channel_layout_default(&audio->codecpar->ch_layout, 1);
    audio->codecpar->bits_per_coded_sample = 8;
    audio->codecpar->block_align = 1;
    audio->codecpar->bit_rate = 64000;

    const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_PCM_ALAW);
    audio_encoder = avcodec_alloc_context3(codec);
    if (!codec || !audio_encoder) {
        rtmp_avformat_close();
        return AVERROR(ENOMEM);
    }
    audio_encoder->sample_rate = audio->codecpar->sample_rate;
    audio_encoder->sample_fmt = AV_SAMPLE_FMT_S16;
    audio_encoder->time_base = av_make_q(1, audio_encoder->sample_rate);
    av_channel_layout_default(&audio_encoder->ch_layout, 1);
    ret = avcodec_open2(audio_encoder, codec, NULL);
    if (ret >= 0)
        ret = swr_alloc_set_opts2(&resampler, &audio_encoder->ch_layout,
                                  AV_SAMPLE_FMT_S16, audio_encoder->sample_rate,
                                  &audio_encoder->ch_layout, AV_SAMPLE_FMT_S16,
                                  aiSampleRate, 0, NULL);
    if (ret >= 0) ret = swr_init(resampler);
    if (ret < 0) {
        rtmp_avformat_close();
        return ret;
    }
    audio_samples_written = 0;

    output->max_interleave_delta = 200000;
    output->interrupt_callback.callback = io_expired;
    set_io_deadline();
    ret = avio_open2(&output->pb, url, AVIO_FLAG_WRITE,
                     &output->interrupt_callback, NULL);
    if (ret < 0) rtmp_avformat_close();
    return ret;
}

static int write_packet(const unsigned char *data, unsigned int size,
                        int64_t pts_us, AVStream *stream, int flags, int64_t duration_us)
{
    if (pts_us < first_video_pts) return 0;
    AVPacket packet = {};
    packet.data = const_cast<unsigned char *>(data);
    packet.size = size;
    packet.stream_index = stream->index;
    packet.pts = packet.dts = av_rescale_q(pts_us - first_video_pts,
                                          microseconds, stream->time_base);
    packet.duration = av_rescale_q(duration_us, microseconds, stream->time_base);
    packet.flags = flags;
    set_io_deadline();
    return av_interleaved_write_frame(output, &packet);
}

int rtmp_avformat_video(const unsigned char *data, unsigned int size,
                        int64_t pts_us, bool key_frame, bool stream_header)
{
    if (!header_written) {
        if (!stream_header) return 0;
        // FLV extracts the AVC configuration from the first Annex B IDR with SPS/PPS.
        video->codecpar->extradata = static_cast<unsigned char *>(
            av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!video->codecpar->extradata) return AVERROR(ENOMEM);
        memcpy(video->codecpar->extradata, data, size);
        video->codecpar->extradata_size = size;

        AVDictionary *options = NULL;
        av_dict_set(&options, "flvflags", "no_duration_filesize", 0);
        set_io_deadline();
        int ret = avformat_write_header(output, &options);
        av_dict_free(&options);
        if (ret < 0) return ret;
        first_video_pts = pts_us;
        header_written = true;
    }

    return write_packet(data, size, pts_us, video,
                        key_frame ? AV_PKT_FLAG_KEY : 0, 1000000 / mainStreamFps);
}

int rtmp_avformat_audio(const unsigned char *data, unsigned int size, int64_t pts_us)
{
    if (!header_written || pts_us < first_video_pts) return 0;

    AVFrame *frame = av_frame_alloc();
    if (!frame) return AVERROR(ENOMEM);
    const int sample_count = size / sizeof(int16_t);
    frame->nb_samples = swr_get_out_samples(resampler, sample_count);
    frame->format = AV_SAMPLE_FMT_S16;
    frame->sample_rate = audio_encoder->sample_rate;
    av_channel_layout_default(&frame->ch_layout, 1);
    int ret = av_frame_get_buffer(frame, 0);
    if (ret >= 0)
        ret = swr_convert(resampler, frame->data, frame->nb_samples, &data, sample_count);
    if (ret <= 0) {
        av_frame_free(&frame);
        return ret;
    }

    // Use the capture clock to preserve gaps, and the output sample count
    // to prevent resampler rounding or capture jitter from overlapping packets.
    int64_t capture_sample = av_rescale_q(pts_us - first_video_pts, microseconds,
                                          audio_encoder->time_base);
    frame->pts = capture_sample > audio_samples_written ? capture_sample : audio_samples_written;
    frame->nb_samples = ret;
    audio_samples_written = frame->pts + frame->nb_samples;
    ret = avcodec_send_frame(audio_encoder, frame);
    av_frame_free(&frame);
    if (ret < 0) return ret;

    AVPacket packet = {};
    ret = avcodec_receive_packet(audio_encoder, &packet);
    if (ret == AVERROR(EAGAIN)) return 0;
    if (ret < 0) return ret;
    av_packet_rescale_ts(&packet, audio_encoder->time_base, audio->time_base);
    packet.stream_index = audio->index;
    set_io_deadline();
    return av_interleaved_write_frame(output, &packet);
}

#endif
