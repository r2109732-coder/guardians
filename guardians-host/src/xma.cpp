// xma.cpp - XMA decoding for the audio processor's XMA contexts (apu.cpp): FFmpeg's XMA2 decoder (libavcodec, LGPL),
// loaded at run time from data\bin (avcodec-63.dll + avutil-61.dll, our minimal build with only the XMA decoders) or,
// for tests, from the folder in GUARDIANS_FFMPEG_DIR. Without it the contexts still run (silence of the right length:
// each packet's frame count says how many samples it holds), so the game's audio keeps its timing.
#include "host.h"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mem.h>
#include <libavutil/log.h>
}
#include <cstdarg>
#include <vector>

static struct {
    bool tried, ok;
    decltype(&avcodec_find_decoder) find_decoder;
    decltype(&avcodec_alloc_context3) alloc_context;
    decltype(&avcodec_open2) open;
    decltype(&avcodec_free_context) free_context;
    decltype(&avcodec_send_packet) send_packet;
    decltype(&avcodec_receive_frame) receive_frame;
    decltype(&avcodec_flush_buffers) flush_buffers;
    decltype(&av_packet_alloc) packet_alloc;
    decltype(&av_packet_free) packet_free;
    decltype(&av_frame_alloc) frame_alloc;
    decltype(&av_frame_free) frame_free;
    decltype(&av_frame_unref) frame_unref;
    decltype(&av_mallocz) mallocz;
    decltype(&av_channel_layout_default) layout_default;
    decltype(&av_log_set_callback) log_set_callback;
    decltype(&av_log_set_level) log_set_level;
    decltype(&avcodec_version) version;
} F;

// FFmpeg's messages: into our log, capped (a broken stream can print one per packet)
static void ff_log(void *, int level, const char *fmt, va_list ap) {
    if (level > AV_LOG_WARNING) return;
    if (strstr(fmt, "skipped samples")) return;   // the decoder's own start-up skip, harmless (no timestamps here)
    static volatile LONG n;
    if (InterlockedIncrement(&n) > 40) return;
    char b[512];
    vsnprintf(b, sizeof b, fmt, ap);
    size_t l = strlen(b);
    while (l && (b[l - 1] == '\n' || b[l - 1] == '\r')) b[--l] = 0;
    hlog("xma: FFmpeg: %s", b);
}

static HMODULE load_from(const std::wstring &dir) {
    if (dir.empty()) return NULL;
    std::wstring d = dir;
    if (d.back() != L'\\' && d.back() != L'/') d += L'\\';
    HMODULE u = LoadLibraryExW((d + L"avutil-61.dll").c_str(), NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    HMODULE c = u ? LoadLibraryExW((d + L"avcodec-63.dll").c_str(), NULL, LOAD_WITH_ALTERED_SEARCH_PATH) : NULL;
    if (c) hlog("xma: FFmpeg from %s", narrow(d).c_str());
    return c;
}

bool xma_available() {
    if (F.tried) return F.ok;
    F.tried = true;
    HMODULE c = load_from(g_dir + L"data\\bin\\");
    if (!c) {
        wchar_t v[MAX_PATH];
        if (GetEnvironmentVariableW(L"GUARDIANS_FFMPEG_DIR", v, MAX_PATH)) c = load_from(v);
    }
    HMODULE u = c ? GetModuleHandleW(L"avutil-61.dll") : NULL;
    if (!c || !u) {
        hlog("xma: no XMA decoder (avcodec-63.dll and avutil-61.dll are not in data\\bin): XMA sounds play as silence");
        return false;
    }
#define GETC(f, n) F.f = (decltype(F.f))(void *)GetProcAddress(c, n)
#define GETU(f, n) F.f = (decltype(F.f))(void *)GetProcAddress(u, n)
    GETC(find_decoder, "avcodec_find_decoder"); GETC(alloc_context, "avcodec_alloc_context3"); GETC(open, "avcodec_open2");
    GETC(free_context, "avcodec_free_context"); GETC(send_packet, "avcodec_send_packet"); GETC(receive_frame, "avcodec_receive_frame");
    GETC(flush_buffers, "avcodec_flush_buffers");
    GETC(packet_alloc, "av_packet_alloc"); GETC(packet_free, "av_packet_free"); GETC(version, "avcodec_version");
    GETU(frame_alloc, "av_frame_alloc"); GETU(frame_free, "av_frame_free"); GETU(frame_unref, "av_frame_unref");
    GETU(mallocz, "av_mallocz"); GETU(layout_default, "av_channel_layout_default"); GETU(log_set_callback, "av_log_set_callback");
    GETU(log_set_level, "av_log_set_level");
#undef GETC
#undef GETU
    F.ok = F.find_decoder && F.alloc_context && F.open && F.free_context && F.send_packet && F.receive_frame && F.flush_buffers && F.packet_alloc &&
           F.packet_free && F.frame_alloc && F.frame_free && F.frame_unref && F.mallocz && F.layout_default && F.version;
    if (!F.ok) { hlog("xma: the FFmpeg found lacks functions we use: XMA sounds play as silence"); return false; }
    unsigned v = F.version();
    if ((v >> 16) != LIBAVCODEC_VERSION_MAJOR) {
        hlog("xma: avcodec %u.%u is not the version we were built for (%d): XMA sounds play as silence", v >> 16, (v >> 8) & 255,
             LIBAVCODEC_VERSION_MAJOR);
        F.ok = false;
        return false;
    }
    if (F.log_set_callback) F.log_set_callback(ff_log);
    if (F.log_set_level) F.log_set_level(AV_LOG_WARNING);
    if (!F.find_decoder(AV_CODEC_ID_XMA2)) { hlog("xma: this FFmpeg has no XMA2 decoder: XMA sounds play as silence"); F.ok = false; return false; }
    hlog("xma: FFmpeg's XMA2 decoder (avcodec %u.%u.%u)", v >> 16, (v >> 8) & 255, v & 255);
    return true;
}

struct XmaDecoder {
    AVCodecContext *ctx;
    AVPacket *pkt;
    AVFrame *frame;
    int channels;
};

XmaDecoder *xma_open(int channels, int rate) {
    if (!xma_available()) return NULL;
    const AVCodec *codec = F.find_decoder(AV_CODEC_ID_XMA2);
    AVCodecContext *c = F.alloc_context(codec);
    if (!c) return NULL;
    F.layout_default(&c->ch_layout, channels);
    c->sample_rate = rate;
    c->block_align = 2048;
    // XMA2WAVEFORMATEX's 34 bytes: one stream; the decoder reads the stream count and channel mask
    c->extradata = (uint8_t *)F.mallocz(34 + AV_INPUT_BUFFER_PADDING_SIZE);
    c->extradata_size = 34;
    c->extradata[0] = 1;                                        // NumStreams
    uint32_t mask = channels == 2 ? 3u : 4u;                    // front left + right, or front center
    memcpy(c->extradata + 2, &mask, 4);
    if (F.open(c, codec, NULL) < 0) {
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 5) hlog("xma: the decoder did not open (%d channel(s), %d Hz)", channels, rate);
        F.free_context(&c);
        return NULL;
    }
    XmaDecoder *d = new XmaDecoder{c, F.packet_alloc(), F.frame_alloc(), channels};
    return d;
}

void xma_close(XmaDecoder *d) {
    if (!d) return;
    F.packet_free(&d->pkt);
    F.frame_free(&d->frame);
    F.free_context(&d->ctx);
    delete d;
}

// the frames the decoder has ready, as interleaved 16-bit samples appended to out: how many
static int take_frames(XmaDecoder *d, std::vector<int16_t> &out);
// The end of the input: the decoder gives out what it held back (FFmpeg keeps the last 4096 samples of a stream until it
// is told the stream is over), then starts afresh for whatever comes next. Returns the number of sample frames added.
int xma_decode_end(XmaDecoder *d, std::vector<int16_t> &out) {
    if (!d) return 0;
    int added = F.send_packet(d->ctx, NULL) >= 0 ? take_frames(d, out) : 0;
    F.flush_buffers(d->ctx);
    return added;
}
// one 2048-byte packet in; every frame it completes comes out as interleaved 16-bit samples (appended to out).
// Returns the number of sample frames added, or -1 if the decoder refused the packet.
int xma_decode_packet(XmaDecoder *d, const uint8_t *packet, std::vector<int16_t> &out) {
    if (!d) return -1;
    std::vector<uint8_t> buf(2048 + AV_INPUT_BUFFER_PADDING_SIZE, 0);
    memcpy(buf.data(), packet, 2048);
    d->pkt->data = buf.data();
    d->pkt->size = 2048;
    int r = F.send_packet(d->ctx, d->pkt);
    d->pkt->data = NULL;
    d->pkt->size = 0;
    if (r < 0 && r != AVERROR(EAGAIN)) return -1;
    return take_frames(d, out);
}
static int take_frames(XmaDecoder *d, std::vector<int16_t> &out) {
    int added = 0;
    while (F.receive_frame(d->ctx, d->frame) >= 0) {
        int n = d->frame->nb_samples, ch = d->channels;
        int fch = d->frame->ch_layout.nb_channels;
        size_t at = out.size();
        out.resize(at + (size_t)n * ch);
        for (int c = 0; c < ch; c++) {
            const float *s = (const float *)d->frame->extended_data[c < fch ? c : 0];
            for (int i = 0; i < n; i++) {
                float v = s[i] * 32768.0f;
                out[at + (size_t)i * ch + c] = (int16_t)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : (int)lrintf(v));
            }
        }
        added += n;
        F.frame_unref(d->frame);
    }
    return added;
}
