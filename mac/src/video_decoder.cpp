/*
 * video_decoder.cpp
 */
#include "video_decoder.hpp"

bool VideoDecoder::init()
{
    return dec_.init();
}

void VideoDecoder::shutdown()
{
    dec_.shutdown();
    if (tex_) { SDL_DestroyTexture(tex_); tex_ = nullptr; }
    lastSeq_ = 0;
    texW_ = texH_ = 0;
}

void VideoDecoder::feed(const uint8_t* data, size_t len)
{
    dec_.feed(data, len);
}

bool VideoDecoder::uploadInto(SDL_Texture* tex)
{
    if (!tex) return false;
    bool ok = false;
    dec_.withLatestYUV([&](const uint8_t* yuv, int w, int h, uint64_t) {
        const uint8_t* u = yuv + (size_t)w * h;
        const uint8_t* v = u + (size_t)w * h / 4;
        SDL_UpdateYUVTexture(tex, nullptr, yuv, w, u, w / 2, v, w / 2);
        ok = true;
    });
    return ok;
}

SDL_Texture* VideoDecoder::uploadIfDirty(SDL_Renderer* renderer)
{
    SDL_Texture* result = tex_;
    dec_.withLatestYUV([&](const uint8_t* yuv, int w, int h, uint64_t seq) {
        if (seq == lastSeq_) { result = tex_; return; }
        lastSeq_ = seq;

        if (!tex_ || texW_ != w || texH_ != h) {
            if (tex_) { SDL_DestroyTexture(tex_); tex_ = nullptr; }
            tex_ = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_IYUV,
                                     SDL_TEXTUREACCESS_STREAMING, w, h);
            texW_ = w;
            texH_ = h;
            if (!tex_) { result = nullptr; return; }
            /* 线性缩放:窗口尺寸和 720p 不完全一致,最近邻会明显发虚/锯齿 */
            SDL_SetTextureScaleMode(tex_, SDL_ScaleModeLinear);
        }

        const uint8_t* u = yuv + (size_t)w * h;
        const uint8_t* v = u + (size_t)w * h / 4;
        SDL_UpdateYUVTexture(tex_, nullptr, yuv, w, u, w / 2, v, w / 2);
        result = tex_;
    });
    return result;
}
