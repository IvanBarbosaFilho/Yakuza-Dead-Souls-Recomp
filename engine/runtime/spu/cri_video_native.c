/* (Dead Souls) cri_video_native.c -- the CRI movie decoder (spu_0009, image 10) through libavcodec.
 *
 * The SPU task decodes an MPEG-1 picture with two SPUs sharing its 45 slices: each takes the next slice
 * index from an atomic counter in main memory (0x257D8, called from 0x03C6C with the counter's address
 * in r4), decodes it, and when the index reaches the slice count (LS 0x2D900) goes to the picture's end
 * (0x03D58), signals the PPU and returns. Here the first claim of a picture decodes the WHOLE picture
 * with libavcodec into the output planes of the picture's descriptor (LS 0x29280) and answers "no slice
 * left"; the other SPU's claims wait for it and get the same answer. Everything else -- the command
 * queues, the PPU signals, the YUV->RGBA converter (spu_0008) -- is the game's own code, unchanged.
 *
 * Checked offline (tools/cri): libavcodec's pictures equal the SPU's to IDCT rounding (66 dB, max 2-3
 * levels on ~1.5% of luma pixels); AV_CODEC_FLAG_LOW_DELAY gives each picture in decode order, as the
 * game expects it in its descriptor right after its command.
 *
 * Descriptor (80 bytes, BE words): 0 type, 1 slice table (entries at +0x280, 128 bytes each: offset of
 * the slice in the picture, its address, bytes to the ring's end, ring base, picture size), 2 Cb, 3 Cr,
 * 4 Y, 5 chroma stride << 16 | luma stride (then the two reference sets, unused here). Sequence header:
 * LS 0x2D400. DS_CRI_NATIVE=0: off (the SPU decodes). */
#include "spu_context.h"
#include "spu_helpers.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#if __has_include(<libavcodec/avcodec.h>)
#include <libavcodec/avcodec.h>
#define CRI_HAVE_AV 1
#else
#define CRI_HAVE_AV 0
#endif

int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));
extern uint8_t* vm_base;

#if CRI_HAVE_AV
static inline uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline void wbe32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

/* one decoder per stream (its input ring) */
#define CRI_STREAMS 4
static struct cri_stream {
    uint32_t ring;                 /* the ring base (slice entry word 3) */
    AVCodecContext* c;
    AVFrame* f;
    AVPacket* p;
    uint8_t seq[256]; int seq_len;
    uint64_t pictures, errors;
} s_st[CRI_STREAMS];
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static uint8_t* s_buf; static size_t s_buf_cap;
static uint64_t s_last_key;       /* the picture decoded last (its first slice's address + output Y) */

static struct cri_stream* stream_for(uint32_t ring)
{
    struct cri_stream* free_s = NULL;
    for (int i = 0; i < CRI_STREAMS; i++) {
        if (s_st[i].c && s_st[i].ring == ring) return &s_st[i];
        if (!s_st[i].c && !free_s) free_s = &s_st[i];
    }
    if (!free_s) {                 /* all taken: reuse the first */
        free_s = &s_st[0];
        avcodec_free_context(&free_s->c); av_frame_free(&free_s->f); av_packet_free(&free_s->p);
    }
    const AVCodec* dec = avcodec_find_decoder(AV_CODEC_ID_MPEG1VIDEO);
    if (!dec) return NULL;
    memset(free_s, 0, sizeof *free_s);
    free_s->c = avcodec_alloc_context3(dec);
    free_s->c->flags |= AV_CODEC_FLAG_LOW_DELAY;   /* each picture out right after its packet (decode order) */
    free_s->c->thread_count = 1;
    if (avcodec_open2(free_s->c, dec, NULL) < 0) { avcodec_free_context(&free_s->c); return NULL; }
    free_s->f = av_frame_alloc(); free_s->p = av_packet_alloc();
    free_s->ring = ring;
    fprintf(stderr, "[cri-native] stream with ring 0x%08X: libavcodec mpeg1video\n", ring);
    return free_s;
}

/* the sequence header's length: 12 bytes, then the intra / non-intra matrices when their flags are set */
static int seq_len(const uint8_t* s)
{
    if (be32(s) != 0x000001B3u) return 0;
    int n = 12;
    if (s[11] & 2) { n += 64; if (s[n - 1] & 1) n += 64; }
    else if (s[11] & 1) n += 64;
    return n;
}

static int decode_picture(spu_context* c, uint32_t total)
{
    const uint8_t* ls = SPU_LS_BASE(c);
    const uint8_t* d = ls + 0x29280u;
    const uint32_t table = be32(d + 4), cb = be32(d + 8), cr = be32(d + 12), y = be32(d + 16), strides = be32(d + 20);
    const uint32_t ls_y = strides & 0xFFFFu, ls_c = strides >> 16;
    /* slice 0's entry: word 0 its offset in the picture (0), then the stream from it as two segments --
     * (word 1 address, word 2 length) up to the ring's end, (word 3, word 4) from the ring's start after
     * the wrap (length 0 when the data did not wrap); 0x030C8 walks them the same way */
    const uint8_t* e = vm_base + table + 0x280u;
    const uint32_t a1 = be32(e + 4), n1 = be32(e + 8), a2 = be32(e + 12), n2 = be32(e + 16);
    if (!total || total > 256 || !n1) return 0;
    const uint64_t key = (uint64_t)a1 << 32 | y;
    if (key == s_last_key) return 1;                        /* the other SPU's claim: done already */
    #define SEG(o) ((o) < n1 ? vm_base + a1 + (o) : vm_base + a2 + ((o) - n1))
    /* the picture's end: after the last slice (its offset, word 0), the next start code that is not a
     * slice's (00 00 01 01..AF) */
    const uint32_t lrel = be32(e + 128u * (total - 1));
    const uint32_t avail = n1 + n2;
    uint32_t size = 0;
    for (uint32_t k = lrel + 4; k + 3 < avail; k++)
        if (!*SEG(k) && !*SEG(k + 1) && *SEG(k + 2) == 1 && (*SEG(k + 3) == 0 || *SEG(k + 3) > 0xAF)) { size = k; break; }
    if (!size) size = avail;                                 /* the data ends with the picture */
    /* the picture header: the CRI demuxer copies the stream's headers for this picture into the block at
     * LS 0x2D400 (sequence header, GOP, picture header), and the ring may not hold it at all (~2% of the
     * pictures: their slices follow the previous picture's). The last picture start code of the block
     * whose temporal reference is the picture's (its info block, descriptor word 14: word 5) is it. */
    const uint8_t* blk = ls + 0x2D400u;
    const uint32_t info = be32(d + 56), tr_want = be32(vm_base + info + 20);
    int hoff = -1, hlen = 0;
    for (int k = 0; k + 8 <= 1152; k++) {
        const uint8_t* q = blk + k;
        if (q[0] || q[1] || q[2] != 1 || q[3] != 0) continue;
        const uint32_t tr = (uint32_t)q[4] << 2 | q[5] >> 6, pt = (q[5] >> 3) & 7u;
        if (pt < 1 || pt > 3 || tr != tr_want) continue;
        hoff = k;
    }
    if (hoff >= 0) {
        hlen = 4;
        while (hoff + hlen + 3 <= 1152 && !(blk[hoff + hlen] == 0 && blk[hoff + hlen + 1] == 0 && blk[hoff + hlen + 2] == 1)) hlen++;
    }
    uint32_t back = 0;                                       /* else: the header in the ring, just before slice 0 */
    if (hoff < 0)
        for (uint32_t k = 4; k <= 32768; k++) {
            const uint8_t* q = vm_base + a1 - k;
            if (q[0] || q[1] || q[2] != 1) continue;
            if (q[3] == 0) { back = k; break; }
            if (q[3] >= 0x01 && q[3] <= 0xAF) break;
        }
    struct cri_stream* st = stream_for(table);
    if (!st) return 0;
    s_last_key = key;
    const int sl = seq_len(ls + 0x2D400u);
    const size_t need = (size_t)sl + (size_t)hlen + back + size + AV_INPUT_BUFFER_PADDING_SIZE;
    if (need > s_buf_cap) { free(s_buf); s_buf_cap = need * 2; s_buf = (uint8_t*)malloc(s_buf_cap); if (!s_buf) { s_buf_cap = 0; return 0; } }
    size_t n = 0;
    if (sl && (sl != st->seq_len || memcmp(st->seq, ls + 0x2D400u, (size_t)sl))) {   /* a new sequence header: send it first */
        memcpy(s_buf, ls + 0x2D400u, (size_t)sl); n = (size_t)sl;
        if ((size_t)sl <= sizeof st->seq) { memcpy(st->seq, ls + 0x2D400u, (size_t)sl); st->seq_len = sl; }
    }
    if (hoff >= 0) { memcpy(s_buf + n, blk + hoff, (size_t)hlen); n += (size_t)hlen; }
    else { memcpy(s_buf + n, vm_base + a1 - back, back); n += back; }
    if (size <= n1) memcpy(s_buf + n, vm_base + a1, size);
    else { memcpy(s_buf + n, vm_base + a1, n1); memcpy(s_buf + n + n1, vm_base + a2, size - n1); }
    n += size;
    #undef SEG
    memset(s_buf + n, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    st->p->data = s_buf; st->p->size = (int)n;
    int got = 0, got_w = 0, got_h = 0;
    if (avcodec_send_packet(st->c, st->p) == 0) {
        while (avcodec_receive_frame(st->c, st->f) == 0) {
            const AVFrame* f = st->f;
            const int w = f->width, h = f->height;
            got_w = w; got_h = h;
            for (int r = 0; r < h; r++) memcpy(vm_base + y + (uint32_t)r * ls_y, f->data[0] + (size_t)r * f->linesize[0], (size_t)w);
            for (int r = 0; r < (h + 1) / 2; r++) {
                memcpy(vm_base + cb + (uint32_t)r * ls_c, f->data[1] + (size_t)r * f->linesize[1], (size_t)(w + 1) / 2);
                memcpy(vm_base + cr + (uint32_t)r * ls_c, f->data[2] + (size_t)r * f->linesize[2], (size_t)(w + 1) / 2);
            }
            got = 1;
        }
    }
    st->pictures++;
    { static const char* dd = (const char*)-1; if (dd == (const char*)-1) dd = getenv("DS_CRI_DUMP");   /* DS_CRI_DUMP=<dir>: the planes of pictures 100..2000 every 37 */
      if (dd && got && st->pictures >= 100 && st->pictures <= 2000 && st->pictures % 37 == 0) {
          char path[512]; snprintf(path, sizeof path, "%s/pic%05llu.yuv", dd, (unsigned long long)st->pictures);
          FILE* f = fopen(path, "wb");
          if (f) {
              for (int r = 0; r < got_h; r++) fwrite(vm_base + y + (uint32_t)r * ls_y, 1, (size_t)got_w, f);
              for (int r = 0; r < got_h / 2; r++) fwrite(vm_base + cb + (uint32_t)r * ls_c, 1, (size_t)got_w / 2, f);
              for (int r = 0; r < got_h / 2; r++) fwrite(vm_base + cr + (uint32_t)r * ls_c, 1, (size_t)got_w / 2, f);
              fclose(f); } } }

    if (!got && st->errors++ < 40)
        fprintf(stderr, "[cri-native] picture %llu at 0x%08X (%u bytes, header %s): no frame out\n", (unsigned long long)st->pictures, a1, size, hoff >= 0 ? "from the block" : back ? "from the ring" : "none");
    if ((st->pictures & 1023) == 1)
        fprintf(stderr, "[cri-native] table 0x%08X: %llu pictures decoded natively (%llu without a frame)\n",
                table, (unsigned long long)st->pictures, (unsigned long long)st->errors);
    return 1;
}

/* 0x257D8: atomic fetch-and-increment of the word at r4 (r3 = a local-store line). The slice claim
 * (return to 0x03C70) is taken over; any other use runs as lifted. */
static int cri_claim(spu_context* c)
{
    if ((c->gpr[0]._u32[0] & SPU_LS_MASK) != 0x03C70u) return 0;
    const uint32_t ea = c->gpr[4]._u32[0];
    const uint32_t total = be32(SPU_LS_BASE(c) + 0x2D900u);
    pthread_mutex_lock(&s_mx);
    uint8_t* w = vm_base + ea;
    const uint32_t old = be32(w);
    uint32_t ret;
    if (old == 0) {
        if (!decode_picture(c, total)) { pthread_mutex_unlock(&s_mx); return 0; }   /* could not: the SPU decodes */
        ret = total;
        wbe32(w, total + 1);
    } else {
        ret = old;
        wbe32(w, old + 1);
    }
    pthread_mutex_unlock(&s_mx);
    c->gpr[3] = spu_link(ret);
    return 1;
}
#endif

/* called by spu_native_entry's first use (spu_channels.c): a constructor alone would be dropped with this
 * object from the static runtime library, which nothing else references */
void cri_native_init(void)
{
    const char* e = getenv("DS_CRI_NATIVE");
    if (e && *e == '0') return;
#if CRI_HAVE_AV
    spu_native_register(10, 0x257D8, cri_claim);
    fprintf(stderr, "[cri-native] CRI movies decoded by libavcodec (DS_CRI_NATIVE=0: off)\n");
#endif
}
