/*
 * h264_decoder.cpp
 */
#include "h264_decoder.hpp"
#include <cstring>

H264Decoder::~H264Decoder()
{
    shutdown();
}

bool H264Decoder::init()
{
    codec_ = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec_) return false;

    parser_ = av_parser_init(AV_CODEC_ID_H264);
    if (!parser_) return false;

    ctx_ = avcodec_alloc_context3(codec_);
    if (!ctx_) return false;

    /* 低延迟:不缓存帧重排(grc 输出不含 B 帧) */
    ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx_->flags2 |= AV_CODEC_FLAG2_FAST;

    /* 切片多线程:提高解码吞吐,同时避免帧级线程带来的额外延迟 */
    ctx_->thread_count = 4;
    ctx_->thread_type = FF_THREAD_SLICE;

    if (avcodec_open2(ctx_, codec_, nullptr) < 0) return false;

    frame_ = av_frame_alloc();
    pkt_ = av_packet_alloc();
    return frame_ && pkt_;
}

void H264Decoder::shutdown()
{
    if (parser_) { av_parser_close(parser_); parser_ = nullptr; }
    if (ctx_) { avcodec_free_context(&ctx_); ctx_ = nullptr; }
    if (frame_) { av_frame_free(&frame_); }
    if (pkt_) { av_packet_free(&pkt_); }
    std::lock_guard<std::mutex> lk(mtx_);
    yuv_.clear();
    w_ = h_ = 0;
    frames_ = 0;
}

void H264Decoder::feed(const uint8_t* data, size_t len)
{
    if (!ctx_) return;

    while (len > 0) {
        uint8_t* out = nullptr;
        int outLen = 0;
        int used = av_parser_parse2(parser_, ctx_, &out, &outLen, data, (int)len,
                                    AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
        data += used;
        len -= used;

        if (outLen > 0) {
            av_packet_unref(pkt_);
            pkt_->data = out;
            pkt_->size = outLen;

            if (avcodec_send_packet(ctx_, pkt_) == 0) {
                while (avcodec_receive_frame(ctx_, frame_) == 0) {
                    if (frame_->format == AV_PIX_FMT_YUV420P) {
                        std::lock_guard<std::mutex> lk(mtx_);
                        w_ = frame_->width;
                        h_ = frame_->height;
                        yuv_.resize((size_t)w_ * h_ * 3 / 2);
                        uint8_t* dst = yuv_.data();
                        /* 逐平面一次拷贝走完(源为连续行,linesize 可能含填充,故按行) */
                        const int planeW[3] = { w_, w_ / 2, w_ / 2 };
                        const int planeH[3] = { h_, h_ / 2, h_ / 2 };
                        for (int p = 0; p < 3; p++) {
                            if (frame_->linesize[p] == planeW[p]) {
                                memcpy(dst, frame_->data[p],
                                       (size_t)planeW[p] * planeH[p]);
                                dst += (size_t)planeW[p] * planeH[p];
                            } else {
                                for (int row = 0; row < planeH[p]; row++) {
                                    memcpy(dst, frame_->data[p] + row * frame_->linesize[p], planeW[p]);
                                    dst += planeW[p];
                                }
                            }
                        }
                        frames_++;
                    }
                }
            }
        }
    }
}

bool H264Decoder::withLatestYUV(const std::function<void(const uint8_t*, int, int, uint64_t)>& fn)
{
    std::lock_guard<std::mutex> lk(mtx_);
    if (w_ <= 0 || h_ <= 0 || yuv_.empty()) return false;
    fn(yuv_.data(), w_, h_, frames_);
    return true;
}

bool H264Decoder::copyLatestYUV(std::vector<uint8_t>& out, int& w, int& h, uint64_t* seq)
{
    std::lock_guard<std::mutex> lk(mtx_);
    if (w_ <= 0 || h_ <= 0 || yuv_.empty()) return false;
    out = yuv_;
    w = w_;
    h = h_;
    if (seq) *seq = frames_;
    return true;
}

int H264Decoder::width()
{
    std::lock_guard<std::mutex> lk(mtx_);
    return w_;
}

int H264Decoder::height()
{
    std::lock_guard<std::mutex> lk(mtx_);
    return h_;
}

uint64_t H264Decoder::framesDecoded()
{
    std::lock_guard<std::mutex> lk(mtx_);
    return frames_;
}
