// Lossless cut / join by FFmpeg packet-level stream copy (the same thing as "ffmpeg -ss A -to B -i in -c copy out"):
// no video or audio decoding or encoding; packets are read once, in order, and written once, in order.
// Each part starts at the key frame at or before its start (sound packets before the start are dropped),
// timestamps are shifted so the parts follow each other, and the MP4 / MKV / Ogg index is rebuilt by the muxer.
#include <jni.h>
#include <unistd.h>
#include <string>
#include <vector>
#include <cmath>
#include <algorithm>
#include <android/log.h>
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/samplefmt.h>
#include <libavutil/avutil.h>
#include <libavutil/mathematics.h>
}
#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "MMCUT", __VA_ARGS__)

struct FdIo { int fd; int64_t size; };
static int rd(void* o, uint8_t* b, int n) { FdIo* f = (FdIo*)o; ssize_t r = read(f->fd, b, n); return r <= 0 ? AVERROR_EOF : (int)r; }
static int wr(void* o, const uint8_t* b, int n) { FdIo* f = (FdIo*)o; int done = 0; while (done < n) { ssize_t r = write(f->fd, b + done, n - done); if (r <= 0) return AVERROR(EIO); done += (int)r; } return n; }
static int64_t sk(void* o, int64_t off, int wh) {
    FdIo* f = (FdIo*)o;
    if (wh == AVSEEK_SIZE) { if (f->size >= 0) return f->size; off_t c = lseek(f->fd, 0, SEEK_CUR), e = lseek(f->fd, 0, SEEK_END); lseek(f->fd, c, SEEK_SET); return e; }
    return lseek(f->fd, off, wh & ~AVSEEK_FORCE);
}

static std::string err(int e) { char b[128]; av_strerror(e, b, sizeof b); return b; }

extern "C" JNIEXPORT jstring JNICALL
Java_com_mymusic_cutter_FfRemux_run(JNIEnv* env, jclass, jint inFd, jint outFd, jstring jfmt, jlongArray jranges, jboolean audioOnly, jobject cb) {
    const char* cf = env->GetStringUTFChars(jfmt, nullptr); std::string fmt = cf; env->ReleaseStringUTFChars(jfmt, cf);
    jsize rn = env->GetArrayLength(jranges); std::vector<jlong> R(rn); env->GetLongArrayRegion(jranges, 0, rn, R.data());
    jclass cbc = env->GetObjectClass(cb); jmethodID onp = env->GetMethodID(cbc, "progress", "(D)Z");
    std::string out;
    AVFormatContext *ic = nullptr, *oc = nullptr; AVIOContext *iio = nullptr, *oio = nullptr;
    FdIo fi{inFd, -1}, fo{outFd, -1};
    AVPacket* pk = av_packet_alloc();
    std::vector<int> map;
    std::vector<int64_t> lastDts;
    int vIn = -1, e = 0;
    int64_t accUs = 0;
    double total = 0; for (int i = 0; i + 1 < rn; i += 2) if (R[i + 1] > R[i]) total += (double)(R[i + 1] - R[i]);
    {
        off_t c = lseek(inFd, 0, SEEK_CUR); fi.size = lseek(inFd, 0, SEEK_END); lseek(inFd, c < 0 ? 0 : c, SEEK_SET);
        iio = avio_alloc_context((uint8_t*)av_malloc(1 << 18), 1 << 18, 0, &fi, rd, nullptr, sk);
        ic = avformat_alloc_context(); ic->pb = iio;
        if ((e = avformat_open_input(&ic, nullptr, nullptr, nullptr)) < 0) { out = "open: " + err(e); goto done; }
        if ((e = avformat_find_stream_info(ic, nullptr)) < 0) { out = "info: " + err(e); goto done; }
        if ((e = avformat_alloc_output_context2(&oc, nullptr, fmt.c_str(), nullptr)) < 0) { out = "format: " + err(e); goto done; }
        map.assign(ic->nb_streams, -1); lastDts.assign(ic->nb_streams, INT64_MIN);
        for (unsigned i = 0; i < ic->nb_streams; i++) {
            AVStream* s = ic->streams[i]; AVMediaType t = s->codecpar->codec_type;
            if (t != AVMEDIA_TYPE_AUDIO && t != AVMEDIA_TYPE_VIDEO) continue;
            if (t == AVMEDIA_TYPE_VIDEO && (audioOnly || (s->disposition & AV_DISPOSITION_ATTACHED_PIC))) continue;
            if (avformat_query_codec(oc->oformat, s->codecpar->codec_id, FF_COMPLIANCE_NORMAL) == 0) continue;
            AVStream* o = avformat_new_stream(oc, nullptr);
            avcodec_parameters_copy(o->codecpar, s->codecpar); o->codecpar->codec_tag = 0;
            o->time_base = s->time_base; o->disposition = s->disposition;
            av_dict_copy(&o->metadata, s->metadata, 0);
            map[i] = o->index;
            if (t == AVMEDIA_TYPE_VIDEO && vIn < 0) vIn = (int)i;
        }
        if (oc->nb_streams == 0) { out = "no streams to copy"; goto done; }
        av_dict_copy(&oc->metadata, ic->metadata, 0);
        oio = avio_alloc_context((uint8_t*)av_malloc(1 << 20), 1 << 20, 1, &fo, nullptr, wr, sk);
        oc->pb = oio; oc->flags |= AVFMT_FLAG_CUSTOM_IO;
        oc->avoid_negative_ts = AVFMT_AVOID_NEG_TS_MAKE_ZERO;
        if ((e = avformat_write_header(oc, nullptr)) < 0) { out = "header: " + err(e); goto done; }
        double doneUs = 0;
        for (int r = 0; r + 1 < rn; r += 2) {
            int64_t s = R[r], en = R[r + 1] < 0 ? INT64_MAX : R[r + 1];
            if (s > 0 && (e = av_seek_frame(ic, -1, av_rescale(s, AV_TIME_BASE, 1000000), AVSEEK_FLAG_BACKWARD)) < 0) {
                avformat_seek_file(ic, -1, INT64_MIN, av_rescale(s, AV_TIME_BASE, 1000000), av_rescale(s, AV_TIME_BASE, 1000000), 0);
            }
            int64_t baseUs = INT64_MIN;   // where this part starts in the input (key frame time when there is a picture)
            int64_t maxEndUs = 0;
            std::vector<char> fin(ic->nb_streams, 0), started(ic->nb_streams, 0);
            int live = 0; for (unsigned i = 0; i < ic->nb_streams; i++) if (map[i] >= 0) live++;
            if (vIn < 0) baseUs = s;
            while (live > 0 && (e = av_read_frame(ic, pk)) >= 0) {
                int si = pk->stream_index;
                if (si < 0 || si >= (int)map.size() || map[si] < 0 || fin[si]) { av_packet_unref(pk); continue; }
                AVStream* is = ic->streams[si]; AVStream* os = oc->streams[map[si]];
                int64_t t = pk->pts != AV_NOPTS_VALUE ? pk->pts : pk->dts;
                if (t == AV_NOPTS_VALUE) { av_packet_unref(pk); continue; }
                int64_t tUs = av_rescale_q(t, is->time_base, AVRational{1, 1000000});
                bool isV = si == vIn;
                if (isV) {
                    if (!started[si]) {
                        if (!(pk->flags & AV_PKT_FLAG_KEY)) { av_packet_unref(pk); continue; }
                        started[si] = 1; if (baseUs == INT64_MIN) baseUs = std::min(tUs, s);
                    }
                    if (en != INT64_MAX && tUs >= en) { fin[si] = 1; live--; av_packet_unref(pk); continue; }
                } else {
                    if (tUs < s) { av_packet_unref(pk); continue; }              // sound before the start: dropped
                    if (en != INT64_MAX && tUs >= en) { fin[si] = 1; live--; av_packet_unref(pk); continue; }
                    if (baseUs == INT64_MIN) { if (vIn >= 0 && !started[vIn]) { av_packet_unref(pk); continue; } baseUs = s; }
                    started[si] = 1;
                }
                // shift so this part follows the previous one
                int64_t shift = av_rescale_q(accUs - baseUs, AVRational{1, 1000000}, is->time_base);
                if (pk->pts != AV_NOPTS_VALUE) pk->pts += shift;
                if (pk->dts != AV_NOPTS_VALUE) pk->dts += shift;
                av_packet_rescale_ts(pk, is->time_base, os->time_base);
                if (pk->dts != AV_NOPTS_VALUE) {
                    if (lastDts[si] != INT64_MIN && pk->dts <= lastDts[si]) pk->dts = lastDts[si] + 1;
                    if (pk->pts != AV_NOPTS_VALUE && pk->pts < pk->dts) pk->pts = pk->dts;
                    lastDts[si] = pk->dts;
                }
                int64_t endUs = tUs + av_rescale_q(pk->duration, is->time_base, AVRational{1, 1000000});
                if (endUs - baseUs > maxEndUs) maxEndUs = endUs - baseUs;
                pk->stream_index = map[si]; pk->pos = -1;
                if ((e = av_interleaved_write_frame(oc, pk)) < 0) { out = "write: " + err(e); goto done; }
                if (total > 0) {
                    double p = (doneUs + (double)(tUs - s)) / total;
                    if (!env->CallBooleanMethod(cb, onp, p)) { out = "cancelled"; goto done; }
                }
            }
            av_packet_unref(pk);
            accUs += maxEndUs;
            doneUs += (double)((en == INT64_MAX ? maxEndUs + s : en) - s);
        }
        if ((e = av_write_trailer(oc)) < 0) { out = "trailer: " + err(e); goto done; }
        avio_flush(oio);
    }
done:
    if (pk) av_packet_free(&pk);
    if (ic) avformat_close_input(&ic);
    if (iio) { av_freep(&iio->buffer); avio_context_free(&iio); }
    if (oc) avformat_free_context(oc);
    if (oio) { av_freep(&oio->buffer); avio_context_free(&oio); }
    if (out.empty()) return nullptr;
    LOG("remux failed: %s", out.c_str());
    return env->NewStringUTF(out.c_str());
}

// ---------------------------------------------------------------------------------------------------------------
// Song finder: FFmpeg audio-only streaming decode. Only the sound stream is read and decoded (every other stream is
// discarded by the demuxer, so no picture is decoded); the loudness is measured as RMS over 20 ms, given every 10 ms
// (each value = the last 20 ms), as dB + 100 (0 = silence, 100 = full scale). fromUs > 0 starts 1 s early to settle.
static double sampleAt(const AVFrame* f, int ch, int i) {
    AVSampleFormat sf = (AVSampleFormat)f->format;
    bool planar = av_sample_fmt_is_planar(sf);
    int chans = f->ch_layout.nb_channels;
    const uint8_t* p = planar ? f->extended_data[ch] : f->extended_data[0];
    int idx = planar ? i : i * chans + ch;
    switch (av_get_packed_sample_fmt(sf)) {
        case AV_SAMPLE_FMT_FLT: return ((const float*)p)[idx];
        case AV_SAMPLE_FMT_DBL: return ((const double*)p)[idx];
        case AV_SAMPLE_FMT_S16: return ((const int16_t*)p)[idx] / 32768.0;
        case AV_SAMPLE_FMT_S32: return ((const int32_t*)p)[idx] / 2147483648.0;
        case AV_SAMPLE_FMT_U8: return (((const uint8_t*)p)[idx] - 128) / 128.0;
        case AV_SAMPLE_FMT_S64: return ((const int64_t*)p)[idx] / 9223372036854775808.0;
        default: return 0;
    }
}

extern "C" JNIEXPORT jfloatArray JNICALL
Java_com_mymusic_cutter_FfRemux_levels(JNIEnv* env, jclass, jint inFd, jlong fromUs, jlong toUs, jobject cb) {
    jclass cbc = env->GetObjectClass(cb); jmethodID onp = env->GetMethodID(cbc, "progress", "(D)Z");
    AVFormatContext* ic = nullptr; AVIOContext* iio = nullptr; AVCodecContext* dc = nullptr;
    AVPacket* pk = av_packet_alloc(); AVFrame* fr = av_frame_alloc();
    FdIo fi{inFd, -1};
    std::vector<float> out;
    bool ok = false;
    int as = -1;
    {
        off_t c = lseek(inFd, 0, SEEK_CUR); fi.size = lseek(inFd, 0, SEEK_END); lseek(inFd, c < 0 ? 0 : c, SEEK_SET);
        iio = avio_alloc_context((uint8_t*)av_malloc(1 << 18), 1 << 18, 0, &fi, rd, nullptr, sk);
        ic = avformat_alloc_context(); ic->pb = iio;
        if (avformat_open_input(&ic, nullptr, nullptr, nullptr) < 0) goto done;
        if (avformat_find_stream_info(ic, nullptr) < 0) goto done;
        const AVCodec* codec = nullptr;
        as = av_find_best_stream(ic, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
        if (as < 0 || !codec) goto done;
        for (unsigned i = 0; i < ic->nb_streams; i++) if ((int)i != as) ic->streams[i]->discard = AVDISCARD_ALL;
        dc = avcodec_alloc_context3(codec);
        avcodec_parameters_to_context(dc, ic->streams[as]->codecpar);
        dc->thread_count = 1;
        if (avcodec_open2(dc, codec, nullptr) < 0) goto done;
        AVStream* st = ic->streams[as];
        int64_t runIn = fromUs > 0 ? 1000000 : 0;
        if (fromUs > 0) av_seek_frame(ic, as, av_rescale_q(fromUs - runIn, AVRational{1, 1000000}, st->time_base), AVSEEK_FLAG_BACKWARD);
        int rate = dc->sample_rate > 0 ? dc->sample_rate : 44100;
        int hop = std::max(1, rate / 100);          // 10 ms
        double blk = 0, prevBlk = -1; int blkN = 0, prevN = 0;
        int64_t skip = -1;                          // samples before fromUs still to drop (set from the first frame time)
        int64_t firstPktUs = AV_NOPTS_VALUE;        // time of the first sound packet after the jump (block time: exact)
        int64_t lastProg = 0;
        double span = toUs > fromUs ? (double)(toUs - fromUs) : (ic->duration > 0 ? (double)ic->duration : 0);
        int64_t limitWins = toUs > fromUs ? (toUs - fromUs) / 10000 : INT64_MAX;
        bool stop = false;
        auto takeFrame = [&](AVFrame* f) {
            int chans = std::max(1, f->ch_layout.nb_channels);
            if (f->sample_rate > 0 && f->sample_rate != rate) { rate = f->sample_rate; hop = std::max(1, rate / 100); }
            if (skip < 0) {
                int64_t ts = firstPktUs != AV_NOPTS_VALUE ? firstPktUs
                           : f->pts != AV_NOPTS_VALUE ? av_rescale_q(f->pts, st->time_base, AVRational{1, 1000000}) : 0;
                skip = fromUs > 0 ? std::max<int64_t>(0, (fromUs - ts) * rate / 1000000) : 0;
            }
            for (int i = 0; i < f->nb_samples && !stop; i++) {
                if (skip > 0) { skip--; continue; }
                double m = 0; for (int c2 = 0; c2 < chans; c2++) m += sampleAt(f, c2, i);
                m /= chans; blk += m * m; blkN++;
                if (blkN >= hop) {
                    double ms = prevN > 0 ? (blk + prevBlk) / (blkN + prevN) : blk / blkN;   // 20 ms RMS
                    double db = 10 * log10(ms + 1e-12); if (db < -100) db = -100; if (db > 0) db = 0;
                    out.push_back((float)(int)(db + 100));
                    prevBlk = blk; prevN = blkN; blk = 0; blkN = 0;
                    if ((int64_t)out.size() >= limitWins) stop = true;
                }
            }
        };
        while (!stop) {
            int e = av_read_frame(ic, pk);
            if (e < 0) { avcodec_send_packet(dc, nullptr); }
            else if (pk->stream_index != as) { av_packet_unref(pk); continue; }
            else {
                if (firstPktUs == AV_NOPTS_VALUE) { int64_t t = pk->pts != AV_NOPTS_VALUE ? pk->pts : pk->dts; if (t != AV_NOPTS_VALUE) firstPktUs = av_rescale_q(t, st->time_base, AVRational{1, 1000000}); }
                avcodec_send_packet(dc, pk); av_packet_unref(pk);
            }
            while (!stop && avcodec_receive_frame(dc, fr) == 0) { takeFrame(fr); av_frame_unref(fr); }
            if (e < 0) break;
            int64_t doneUs = (int64_t)out.size() * 10000;
            if (doneUs - lastProg >= 2000000) {
                lastProg = doneUs;
                if (!env->CallBooleanMethod(cb, onp, span > 0 ? doneUs / span : 0.0)) goto done;
            }
        }
        ok = true;
    }
done:
    if (fr) av_frame_free(&fr);
    if (pk) av_packet_free(&pk);
    if (dc) avcodec_free_context(&dc);
    if (ic) avformat_close_input(&ic);
    if (iio) { av_freep(&iio->buffer); avio_context_free(&iio); }
    if (!ok || out.empty()) return nullptr;
    jfloatArray a = env->NewFloatArray((jsize)out.size());
    env->SetFloatArrayRegion(a, 0, (jsize)out.size(), out.data());
    return a;
}

// Video data rate per second (bytes of picture packets in each second), read without decoding anything.
// A jump in it marks a different clip or a quality change.
extern "C" JNIEXPORT jfloatArray JNICALL
Java_com_mymusic_cutter_FfRemux_videoRates(JNIEnv* env, jclass, jint inFd) {
    AVFormatContext* ic = nullptr; AVIOContext* iio = nullptr; AVPacket* pk = av_packet_alloc();
    FdIo fi{inFd, -1}; std::vector<float> out; int vs = -1; bool ok = false;
    {
        off_t c = lseek(inFd, 0, SEEK_CUR); fi.size = lseek(inFd, 0, SEEK_END); lseek(inFd, c < 0 ? 0 : c, SEEK_SET);
        iio = avio_alloc_context((uint8_t*)av_malloc(1 << 18), 1 << 18, 0, &fi, rd, nullptr, sk);
        ic = avformat_alloc_context(); ic->pb = iio;
        if (avformat_open_input(&ic, nullptr, nullptr, nullptr) < 0) goto done;
        if (avformat_find_stream_info(ic, nullptr) < 0) goto done;
        vs = av_find_best_stream(ic, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (vs < 0) goto done;
        for (unsigned i = 0; i < ic->nb_streams; i++) if ((int)i != vs) ic->streams[i]->discard = AVDISCARD_ALL;
        AVStream* st = ic->streams[vs];
        while (av_read_frame(ic, pk) >= 0) {
            if (pk->stream_index == vs) {
                int64_t t = pk->dts != AV_NOPTS_VALUE ? pk->dts : pk->pts;
                if (t != AV_NOPTS_VALUE) {
                    int64_t sec = av_rescale_q(t, st->time_base, AVRational{1, 1}); if (sec < 0) sec = 0;
                    if (sec < 200000) { if ((int64_t)out.size() <= sec) out.resize(sec + 1, 0.f); out[sec] += pk->size; }
                }
            }
            av_packet_unref(pk);
        }
        ok = true;
    }
done:
    if (pk) av_packet_free(&pk);
    if (ic) avformat_close_input(&ic);
    if (iio) { av_freep(&iio->buffer); avio_context_free(&iio); }
    if (!ok || out.empty()) return nullptr;
    jfloatArray a = env->NewFloatArray((jsize)out.size()); env->SetFloatArrayRegion(a, 0, (jsize)out.size(), out.data()); return a;
}

// ---------------------------------------------------------------------------------------------------------------
// Many parts in ONE pass: the file is opened once and read once, in order; each packet goes to the part it belongs
// to. A part with a picture starts at the key frame at or before its start: the packets since the last key frame are
// kept in memory, so they can be given to the next part too (no going back in the file, no second reading).
struct Part { int64_t s, e; AVFormatContext* oc = nullptr; AVIOContext* io = nullptr; FdIo fo{-1, -1};
              bool started = false, done = false, vKey = false; int64_t base = 0; std::vector<int64_t> lastDts; };

extern "C" JNIEXPORT jstring JNICALL
Java_com_mymusic_cutter_FfRemux_runMulti(JNIEnv* env, jclass, jint inFd, jintArray jouts, jstring jfmt, jlongArray jranges, jboolean audioOnly, jobject cb) {
    const char* cf = env->GetStringUTFChars(jfmt, nullptr); std::string fmt = cf; env->ReleaseStringUTFChars(jfmt, cf);
    jsize no = env->GetArrayLength(jouts); std::vector<jint> O(no); env->GetIntArrayRegion(jouts, 0, no, O.data());
    std::vector<jlong> R(no * 2); env->GetLongArrayRegion(jranges, 0, no * 2, R.data());
    jclass cbc = env->GetObjectClass(cb); jmethodID onp = env->GetMethodID(cbc, "progress", "(D)Z");
    std::string out; int e = 0;
    AVFormatContext* ic = nullptr; AVIOContext* iio = nullptr; FdIo fi{inFd, -1};
    AVPacket* pk = av_packet_alloc();
    std::vector<Part> P(no);
    std::vector<int> map; int vIn = -1;
    std::vector<AVPacket*> gop;     // video packets since the last key frame
    int64_t gopKeyUs = INT64_MIN;
    double total = 0;
    for (int i = 0; i < no; i++) { P[i].s = R[2 * i]; P[i].e = R[2 * i + 1] < 0 ? INT64_MAX : R[2 * i + 1]; P[i].fo.fd = O[i]; }
    {
        off_t c = lseek(inFd, 0, SEEK_CUR); fi.size = lseek(inFd, 0, SEEK_END); lseek(inFd, c < 0 ? 0 : c, SEEK_SET);
        iio = avio_alloc_context((uint8_t*)av_malloc(1 << 18), 1 << 18, 0, &fi, rd, nullptr, sk);
        ic = avformat_alloc_context(); ic->pb = iio;
        if ((e = avformat_open_input(&ic, nullptr, nullptr, nullptr)) < 0) { out = "open: " + err(e); goto done; }
        if ((e = avformat_find_stream_info(ic, nullptr)) < 0) { out = "info: " + err(e); goto done; }
        int64_t durUs = ic->duration > 0 ? ic->duration : 0;
        for (auto& p : P) total += (double)((p.e == INT64_MAX ? std::max(durUs, p.s) : p.e) - p.s);
        map.assign(ic->nb_streams, -1);
        int nOut = 0;
        for (unsigned i = 0; i < ic->nb_streams; i++) {
            AVStream* s = ic->streams[i]; AVMediaType t = s->codecpar->codec_type;
            if (t != AVMEDIA_TYPE_AUDIO && t != AVMEDIA_TYPE_VIDEO) { s->discard = AVDISCARD_ALL; continue; }
            if (t == AVMEDIA_TYPE_VIDEO && (audioOnly || (s->disposition & AV_DISPOSITION_ATTACHED_PIC))) { s->discard = AVDISCARD_ALL; continue; }
            const AVOutputFormat* of = av_guess_format(fmt.c_str(), nullptr, nullptr);
            if (!of || avformat_query_codec(of, s->codecpar->codec_id, FF_COMPLIANCE_NORMAL) == 0) { s->discard = AVDISCARD_ALL; continue; }
            map[i] = nOut++;
            if (t == AVMEDIA_TYPE_VIDEO && vIn < 0) vIn = (int)i;
        }
        if (nOut == 0) { out = "no streams to copy"; goto done; }
        for (auto& p : P) {
            if ((e = avformat_alloc_output_context2(&p.oc, nullptr, fmt.c_str(), nullptr)) < 0) { out = "format: " + err(e); goto done; }
            for (unsigned i = 0; i < ic->nb_streams; i++) if (map[i] >= 0) {
                AVStream* s = ic->streams[i]; AVStream* o = avformat_new_stream(p.oc, nullptr);
                avcodec_parameters_copy(o->codecpar, s->codecpar); o->codecpar->codec_tag = 0; o->time_base = s->time_base;
                o->disposition = s->disposition; av_dict_copy(&o->metadata, s->metadata, 0);
            }
            av_dict_copy(&p.oc->metadata, ic->metadata, 0);
            p.lastDts.assign(ic->nb_streams, INT64_MIN);
        }
        // start reading a little before the first part
        int64_t first = P[0].s; for (auto& p : P) first = std::min(first, p.s);
        if (first > 2000000) av_seek_frame(ic, -1, av_rescale(first - 1000000, AV_TIME_BASE, 1000000), AVSEEK_FLAG_BACKWARD);
        auto writeTo = [&](Part& p, AVPacket* src, int si) -> bool {
            AVPacket* q = av_packet_clone(src); AVStream* is = ic->streams[si]; AVStream* os = p.oc->streams[map[si]];
            int64_t shift = av_rescale_q(-p.base, AVRational{1, 1000000}, is->time_base);
            if (q->pts != AV_NOPTS_VALUE) q->pts += shift; if (q->dts != AV_NOPTS_VALUE) q->dts += shift;
            av_packet_rescale_ts(q, is->time_base, os->time_base);
            if (q->dts != AV_NOPTS_VALUE) { if (p.lastDts[si] != INT64_MIN && q->dts <= p.lastDts[si]) q->dts = p.lastDts[si] + 1; if (q->pts != AV_NOPTS_VALUE && q->pts < q->dts) q->pts = q->dts; p.lastDts[si] = q->dts; }
            q->stream_index = map[si]; q->pos = -1;
            int r = av_interleaved_write_frame(p.oc, q); av_packet_free(&q);
            if (r < 0) { out = "write: " + err(r); return false; }
            return true;
        };
        auto startPart = [&](Part& p) -> bool {
            p.io = avio_alloc_context((uint8_t*)av_malloc(1 << 20), 1 << 20, 1, &p.fo, nullptr, wr, sk);
            p.oc->pb = p.io; p.oc->flags |= AVFMT_FLAG_CUSTOM_IO; p.oc->avoid_negative_ts = AVFMT_AVOID_NEG_TS_MAKE_ZERO;
            int r = avformat_write_header(p.oc, nullptr); if (r < 0) { out = "header: " + err(r); return false; }
            p.started = true;
            bool haveKey = vIn >= 0 && gopKeyUs != INT64_MIN && !gop.empty();
            p.base = haveKey ? std::min(gopKeyUs, p.s) : p.s;
            if (haveKey) { p.vKey = true; for (AVPacket* g : gop) if (!writeTo(p, g, g->stream_index)) return false; }
            return true;
        };
        auto endPart = [&](Part& p) -> bool { p.done = true; int r = av_write_trailer(p.oc); avio_flush(p.io); if (r < 0) { out = "trailer: " + err(r); return false; } return true; };
        double doneUs = 0; int64_t lastProg = 0;
        while ((e = av_read_frame(ic, pk)) >= 0) {
            int si = pk->stream_index;
            if (si < 0 || si >= (int)map.size() || map[si] < 0) { av_packet_unref(pk); continue; }
            AVStream* is = ic->streams[si];
            int64_t t = pk->pts != AV_NOPTS_VALUE ? pk->pts : pk->dts;
            if (t == AV_NOPTS_VALUE) { av_packet_unref(pk); continue; }
            int64_t tUs = av_rescale_q(t, is->time_base, AVRational{1, 1000000});
            bool isV = si == vIn;
            // pictures end by decode time, so frames shown before the end but stored after it are kept
            int64_t endUs = (isV && pk->dts != AV_NOPTS_VALUE) ? av_rescale_q(pk->dts, is->time_base, AVRational{1, 1000000}) : tUs;
            if (isV) {
                if (pk->flags & AV_PKT_FLAG_KEY) { for (AVPacket* g : gop) av_packet_free(&g); gop.clear(); gopKeyUs = tUs; }
                if (gopKeyUs != INT64_MIN && gop.size() < 2000) gop.push_back(av_packet_clone(pk));
            }
            bool allDone = true;
            for (auto& p : P) {
                if (p.done) continue; allDone = false;
                if (!p.started) {
                    if (tUs < p.s) continue;
                    if (isV && gopKeyUs == INT64_MIN) continue;
                    if (!startPart(p)) goto done;
                    if (isV) continue;   // this packet was already written from the key-frame store
                }
                if (endUs >= p.e) { if (vIn < 0 || isV) { if (!endPart(p)) goto done; } continue; }
                if (!isV && tUs < p.s) continue;
                if (isV && !p.vKey) { if (!(pk->flags & AV_PKT_FLAG_KEY)) continue; p.vKey = true; }
                if (!writeTo(p, pk, si)) goto done;
            }
            av_packet_unref(pk);
            if (allDone) break;
            if (total > 0 && tUs - lastProg > 1000000) { lastProg = tUs; doneUs = 0; for (auto& p : P) { if (p.done) doneUs += (double)(p.e - p.s); else if (p.started) doneUs += (double)(std::min(tUs, p.e) - p.s); }
                if (!env->CallBooleanMethod(cb, onp, doneUs / total)) { out = "cancelled"; goto done; } }
        }
        for (auto& p : P) { if (!p.started) { out = "a part was never reached"; goto done; } if (!p.done && !endPart(p)) goto done; }
    }
done:
    for (AVPacket* g : gop) av_packet_free(&g);
    if (pk) av_packet_free(&pk);
    if (ic) avformat_close_input(&ic);
    if (iio) { av_freep(&iio->buffer); avio_context_free(&iio); }
    for (auto& p : P) { if (p.oc) avformat_free_context(p.oc); if (p.io) { av_freep(&p.io->buffer); avio_context_free(&p.io); } }
    if (out.empty()) return nullptr;
    LOG("multi remux failed: %s", out.c_str());
    return env->NewStringUTF(out.c_str());
}

// Times (µs from the start) of the key frames (full pictures) of the video: from the file's own index when it has one
// (MP4), else by reading the packets without decoding anything.
extern "C" JNIEXPORT jlongArray JNICALL
Java_com_mymusic_cutter_FfRemux_keyframes(JNIEnv* env, jclass, jint inFd) {
    AVFormatContext* ic = nullptr; AVIOContext* iio = nullptr; AVPacket* pk = av_packet_alloc();
    FdIo fi{inFd, -1}; std::vector<jlong> out; int vs = -1; bool ok = false;
    {
        off_t c = lseek(inFd, 0, SEEK_CUR); fi.size = lseek(inFd, 0, SEEK_END); lseek(inFd, c < 0 ? 0 : c, SEEK_SET);
        iio = avio_alloc_context((uint8_t*)av_malloc(1 << 18), 1 << 18, 0, &fi, rd, nullptr, sk);
        ic = avformat_alloc_context(); ic->pb = iio;
        if (avformat_open_input(&ic, nullptr, nullptr, nullptr) < 0) goto done;
        if (avformat_find_stream_info(ic, nullptr) < 0) goto done;
        vs = av_find_best_stream(ic, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (vs < 0) goto done;
        AVStream* st = ic->streams[vs];
        int64_t st0 = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
        int n = avformat_index_get_entries_count(st);
        double durS = ic->duration > 0 ? ic->duration / 1e6 : 0;
        for (int i = 0; i < n; i++) { const AVIndexEntry* e = avformat_index_get_entry(st, i); if (e && (e->flags & AVINDEX_KEYFRAME))
            out.push_back(av_rescale_q(e->timestamp - st0, st->time_base, AVRational{1, 1000000})); }
        // an index with few key frames (MKV/WebM cues) is not the full list: read the packets instead
        if (out.size() < 2 || (durS > 0 && out.size() < durS / 12)) {
            out.clear();
            for (unsigned i = 0; i < ic->nb_streams; i++) if ((int)i != vs) ic->streams[i]->discard = AVDISCARD_ALL;
            while (av_read_frame(ic, pk) >= 0) {
                if (pk->stream_index == vs && (pk->flags & AV_PKT_FLAG_KEY)) {
                    int64_t t = pk->pts != AV_NOPTS_VALUE ? pk->pts : pk->dts;
                    if (t != AV_NOPTS_VALUE) out.push_back(av_rescale_q(t - st0, st->time_base, AVRational{1, 1000000}));
                }
                av_packet_unref(pk);
            }
        }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        ok = out.size() >= 2;
    }
done:
    if (pk) av_packet_free(&pk);
    if (ic) avformat_close_input(&ic);
    if (iio) { av_freep(&iio->buffer); avio_context_free(&iio); }
    if (!ok) return nullptr;
    jlongArray a = env->NewLongArray((jsize)out.size()); env->SetLongArrayRegion(a, 0, (jsize)out.size(), out.data()); return a;
}
