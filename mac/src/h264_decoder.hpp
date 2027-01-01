/*
 * h264_decoder.hpp
 * 纯 FFmpeg 的 H.264 解码核心(不依赖 SDL):
 * 喂 Annex-B NAL -> 解码 -> 持最新 YUV420P 帧
 * App 的 VideoDecoder 负责上传纹理,CLI 的 watch 可直接取帧
 */
#pragma once

#include <cstdint>
#include <cstddef>
#include <functional>
#include <mutex>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
}

class H264Decoder {
public:
    ~H264Decoder();

    bool init();
    void shutdown();

    /* 流线程调用:喂一个 Annex-B NAL(可含 SPS/PPS 前缀) */
    void feed(const uint8_t* data, size_t len);

    /* 持锁访问最新帧(YUV420P 紧凑存放)。没有帧时返回 false。
       fn 内不要回调 feed(会死锁) */
    bool withLatestYUV(const std::function<void(const uint8_t* yuv, int w, int h, uint64_t seq)>& fn);

    /* 复制一份最新帧(YUV420P 紧凑存放),供无 SDL 的 CLI 取帧编码。
       seq 每次解码更新递增,调用方可据此跳过重复帧 */
    bool copyLatestYUV(std::vector<uint8_t>& out, int& w, int& h, uint64_t* seq = nullptr);

    int width();
    int height();
    uint64_t framesDecoded();

private:
    const AVCodec* codec_ = nullptr;
    AVCodecParserContext* parser_ = nullptr;
    AVCodecContext* ctx_ = nullptr;
    AVFrame* frame_ = nullptr;
    AVPacket* pkt_ = nullptr;

    std::mutex mtx_;
    std::vector<uint8_t> yuv_;   /* Y|U|V 紧凑存放 */
    int w_ = 0, h_ = 0;
    uint64_t frames_ = 0;        /* 同时充当帧序号,每次更新递增 */
};
