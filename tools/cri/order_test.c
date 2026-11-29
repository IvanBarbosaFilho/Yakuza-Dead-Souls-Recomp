/* order_test.c -- does libavcodec's mpeg1video give each picture in DECODE order with LOW_DELAY?
 * For every packet (one picture), print the type of the frame that comes out right after it. */
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <stdio.h>
#include <stdint.h>
static uint32_t sum(const AVFrame* f) { uint32_t s = 0; for (int y = 0; y < f->height; y += 7) for (int x = 0; x < f->width; x += 7) s = s * 31 + f->data[0][y * f->linesize[0] + x]; return s; }
int main(int argc, char** argv)
{
    const int low = argc > 2;
    AVFormatContext* fmt = NULL;
    if (avformat_open_input(&fmt, argv[1], NULL, NULL) < 0 || avformat_find_stream_info(fmt, NULL) < 0) return 1;
    const int vs = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    const AVCodec* dec = avcodec_find_decoder(fmt->streams[vs]->codecpar->codec_id);
    AVCodecContext* c = avcodec_alloc_context3(dec);
    avcodec_parameters_to_context(c, fmt->streams[vs]->codecpar);
    if (low) c->flags |= AV_CODEC_FLAG_LOW_DELAY;
    c->thread_count = 1;
    if (avcodec_open2(c, dec, NULL) < 0) return 1;
    AVPacket* p = av_packet_alloc(); AVFrame* f = av_frame_alloc();
    int n = 0, outs = 0;
    while (av_read_frame(fmt, p) >= 0 && n < 40) {
        if (p->stream_index == vs) {
            avcodec_send_packet(c, p);
            int got = 0;
            while (avcodec_receive_frame(c, f) == 0) { printf("pkt %2d -> out %c %08X\n", n, av_get_picture_type_char(f->pict_type), sum(f)); got++; outs++; }
            if (!got) printf("pkt %2d -> (nothing)\n", n);
            n++;
        }
        av_packet_unref(p);
    }
    return 0;
}
