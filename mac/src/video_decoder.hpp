/*
 * video_decoder.hpp
 * App 用的 SDL 纹理包装:核心解码在 h264_decoder,
 * UI 线程每帧调 uploadIfDirty() 把新帧灌进 SDL 纹理
 */
#pragma once

#include <cstdint>
#include <cstddef>

#include <SDL.h>

#include "h264_decoder.hpp"

class VideoDecoder {
public:
    bool init();
    void shutdown();

    /* 流线程调用:喂一个 Annex-B NAL(可含 SPS/PPS 前缀) */
    void feed(const uint8_t* data, size_t len);

    /* UI 线程调用:有新帧则更新纹理;返回可渲染纹理(可能为 nullptr) */
    SDL_Texture* uploadIfDirty(SDL_Renderer* renderer);

    /* 独立窗口调用:把最新 YUV 帧灌进外部纹理(纹理须为 IYUV/STREAMING) */
    bool uploadInto(SDL_Texture* tex);

    int width() { return dec_.width(); }
    int height() { return dec_.height(); }
    uint64_t framesDecoded() { return dec_.framesDecoded(); }

private:
    H264Decoder dec_;
    SDL_Texture* tex_ = nullptr;
    uint64_t lastSeq_ = 0;
    int texW_ = 0, texH_ = 0;
};
