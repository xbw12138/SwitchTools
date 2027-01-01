/*
 * jpeg_encoder.hpp
 * YUV420P -> JPEG(libswscale 转 YUVJ420P,libavcodec MJPEG 编码)
 * 只给无 SDL 的 CLI watch 用
 */
#pragma once

#include <cstdint>
#include <cstddef>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}

class JpegEncoder {
public:
    ~JpegEncoder();

    /* 尺寸变化时会自动重建;quality 1..100 */
    bool encode(const uint8_t* yuv420p, int w, int h, int quality,
                std::vector<uint8_t>& out);

private:
    bool ensure(int w, int h, int quality);
    void reset();

    SwsContext* sws_ = nullptr;
    AVCodecContext* ctx_ = nullptr;
    AVFrame* frame_ = nullptr;
    AVPacket* pkt_ = nullptr;
    int w_ = 0, h_ = 0, quality_ = 0;
    int64_t pts_ = 0;
};
