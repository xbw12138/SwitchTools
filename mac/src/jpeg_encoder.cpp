/*
 * jpeg_encoder.cpp
 */
#include "jpeg_encoder.hpp"

#include <algorithm>
#include <cstring>

extern "C" {
#include <libavutil/log.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
}

namespace {

/* YUV420P(有限范围) -> YUVJ420P(全范围),MJPEG 编码器只吃后者。
   以 YUVJ420P 为目标格式时 swscale 会做范围换算;这里再显式指定
   srcRange=0 / dstRange=1,避免默认判断把亮度压扁 */
SwsContext* makeSws(int w, int h)
{
    /* YUVJ420P 在当前 FFmpeg 标记为 deprecated,swscale 每次初始化
       都会打一条 warning;只掩盖这一条告警级别,错误仍会打印 */
    av_log_set_level(AV_LOG_ERROR);
    SwsContext* sws = sws_getContext(w, h, AV_PIX_FMT_YUV420P,
                                     w, h, AV_PIX_FMT_YUVJ420P,
                                     SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws) return nullptr;
    int srcRange = 0, dstRange = 1;
    int brightness = 0, contrast = 0, saturation = 0;
    int* invTable = nullptr;
    int* table = nullptr;
    sws_getColorspaceDetails(sws, &invTable, &srcRange, &table, &dstRange,
                             &brightness, &contrast, &saturation);
    sws_setColorspaceDetails(sws, invTable, 0, table, 1,
                             brightness, contrast, saturation);
    return sws;
}

} // namespace

JpegEncoder::~JpegEncoder()
{
    reset();
}

void JpegEncoder::reset()
{
    if (pkt_) { av_packet_free(&pkt_); pkt_ = nullptr; }
    if (frame_) { av_frame_free(&frame_); frame_ = nullptr; }
    if (ctx_) { avcodec_free_context(&ctx_); ctx_ = nullptr; }
    if (sws_) { sws_freeContext(sws_); sws_ = nullptr; }
    w_ = h_ = quality_ = 0;
}

bool JpegEncoder::ensure(int w, int h, int quality)
{
    if (w <= 0 || h <= 0) return false;
    if (ctx_ && w_ == w && h_ == h && quality_ == quality)
        return true;

    reset();

    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (!codec) return false;

    ctx_ = avcodec_alloc_context3(codec);
    if (!ctx_) return false;
    ctx_->width = w;
    ctx_->height = h;
    ctx_->pix_fmt = AV_PIX_FMT_YUVJ420P;
    ctx_->time_base = AVRational{1, 30};
    ctx_->flags |= AV_CODEC_FLAG_QSCALE;
    /* quality 100 -> qscale 2(最好),1 -> qscale 31(最差) */
    const int q = std::clamp(31 - quality * 29 / 100, 2, 31);
    ctx_->global_quality = q * FF_QP2LAMBDA;
    av_opt_set_int(ctx_->priv_data, "qscale", q, 0);

    if (avcodec_open2(ctx_, codec, nullptr) < 0) return false;

    sws_ = makeSws(w, h);
    if (!sws_) return false;

    frame_ = av_frame_alloc();
    if (!frame_) return false;
    frame_->format = AV_PIX_FMT_YUVJ420P;
    frame_->width = w;
    frame_->height = h;
    if (av_frame_get_buffer(frame_, 32) < 0) return false;

    pkt_ = av_packet_alloc();
    if (!pkt_) return false;

    w_ = w; h_ = h; quality_ = quality;
    return true;
}

bool JpegEncoder::encode(const uint8_t* yuv420p, int w, int h, int quality,
                         std::vector<uint8_t>& out)
{
    if (!ensure(w, h, std::clamp(quality, 1, 100))) return false;

    if (av_frame_make_writable(frame_) < 0) return false;

    const uint8_t* srcSlice[3] = { yuv420p, yuv420p + (size_t)w * h,
                                   yuv420p + (size_t)w * h + (size_t)(w / 2) * (h / 2) };
    const int srcStride[3] = { w, w / 2, w / 2 };
    if (sws_scale(sws_, srcSlice, srcStride, 0, h, frame_->data, frame_->linesize) != h)
        return false;

    frame_->pts = pts_++;
    frame_->pict_type = AV_PICTURE_TYPE_NONE;

    if (avcodec_send_frame(ctx_, frame_) < 0) return false;

    bool got = false;
    while (true) {
        av_packet_unref(pkt_);
        int rc = avcodec_receive_packet(ctx_, pkt_);
        if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) break;
        if (rc < 0) return false;
        out.assign(pkt_->data, pkt_->data + pkt_->size);
        got = true;
    }
    return got;
}
