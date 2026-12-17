// Lossless cut / join by FFmpeg packet-level stream copy (the same thing as "ffmpeg -ss A -to B -i in -c copy out"):
// no video or audio decoding or encoding; packets are read once, in order, and written once, in order.
// Each part starts at the key frame at or before its start (sound packets before the start are dropped),
// timestamps are shifted so the parts follow each other, and the MP4 / MKV / Ogg index is rebuilt by the muxer.
#include <jni.h>
#include <unistd.h>
#include <string>
#include <vector>
#include <android/log.h>
extern "C" {
#include <libavformat/avformat.h>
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
            if (avformat_query_codec(oc->oformat, s->codecpar->codec_id, FF_COMPLIANCE_NORMAL) != 1) continue;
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
