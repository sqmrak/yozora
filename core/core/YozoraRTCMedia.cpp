#include "YozoraRTCMedia.h"
#include <rtc/rtcpreceivingsession.hpp>
#include <rtc/rtcpsrreporter.hpp>
#include <rtc/rtcpnackresponder.hpp>
#include <rtc/vp8rtppacketizer.hpp>
#include <rtc/vp8rtpdepacketizer.hpp>
#include <vpx/vp8cx.h>
#include <vpx/vp8dx.h>
#include <openssl/rand.h>
#include <algorithm>
#include <array>
#include <cstring>

namespace YozoraRTC {

constexpr unsigned frame_width = 320;
constexpr unsigned frame_height = 240;
constexpr unsigned audio_samples = 960;

Media::~Media()
{
    m_input.reset();
    if (m_track)
        m_track->close();
    if (m_encoder)
        opus_encoder_destroy(m_encoder);
    if (m_decoder)
        opus_decoder_destroy(m_decoder);
    if (m_vp8Encoder.iface)
        vpx_codec_destroy(&m_vp8Encoder);
    if (m_vp8Decoder.iface)
        vpx_codec_destroy(&m_vp8Decoder);
}

void Media::attach(rtc::PeerConnection& pc, const std::string& mid, int payload, Direction direction)
{
    if (m_track) {
        if (m_mid != mid || m_payload != payload)
            throw std::invalid_argument("changed RTP mapping");
        return;
    }
    uint32_t ssrc;
    if (RAND_bytes(reinterpret_cast<unsigned char*>(&ssrc), sizeof(ssrc)) != 1)
        throw std::runtime_error("SSRC generation failed");
    auto cname = std::to_string(ssrc);
    auto config = std::make_shared<rtc::RtpPacketizationConfig>(ssrc, cname, payload, m_video ? 90000 : 48000);
    std::shared_ptr<rtc::MediaHandler> handler;
    if (m_video) {
        rtc::Description::Video video(mid, direction);
        video.addVP8Codec(payload);
        if (direction != Direction::RecvOnly)
            video.addSSRC(ssrc, cname, "yozora", "video");
        m_track = pc.addTrack(video);
        handler = std::make_shared<rtc::VP8RtpPacketizer>(config, 1100);
        handler->addToChain(std::make_shared<rtc::VP8RtpDepacketizer>());
    } else {
        rtc::Description::Audio audio(mid, direction);
        audio.addOpusCodec(payload);
        if (direction != Direction::RecvOnly)
            audio.addSSRC(ssrc, cname, "yozora", "audio");
        m_track = pc.addTrack(audio);
        handler = std::make_shared<rtc::OpusRtpPacketizer>(config);
        handler->addToChain(std::make_shared<rtc::OpusRtpDepacketizer>());
    }
    m_mid = mid;
    m_payload = payload;
    handler->addToChain(std::make_shared<rtc::RtcpSrReporter>(config));
    handler->addToChain(std::make_shared<rtc::RtcpNackResponder>(128));
    handler->addToChain(std::make_shared<rtc::RtcpReceivingSession>());
    m_track->setMediaHandler(handler);
    std::weak_ptr<Input> weak = m_input;
    m_track->onFrame([weak, payload, video = m_video](rtc::binary frame, rtc::FrameInfo info) {
        if (info.payloadType != payload || frame.empty() || frame.size() > (video ? 512u * 1024 : 1275u))
            return;
        if (auto input = weak.lock()) {
            std::lock_guard guard(input->lock);
            if (input->frames.size() >= (video ? 3u : 12u))
                input->frames.pop_front();
            input->frames.push_back(std::move(frame));
        }
    });
}

void Media::send(const uint8_t* bytes, size_t length)
{
    if (!open() || !bytes)
        throw std::runtime_error("track is not open");
    if (m_video) {
        if (length != frame_width * frame_height * 4)
            throw std::invalid_argument("invalid RGBA frame");
        sendVideo(bytes);
        return;
    }
    if (length != audio_samples * sizeof(int16_t))
        throw std::invalid_argument("invalid PCM frame");
    if (!m_encoder) {
        int error;
        m_encoder = opus_encoder_create(48000, 1, OPUS_APPLICATION_VOIP, &error);
        if (!m_encoder)
            throw std::runtime_error("Opus encoder unavailable");
    }
    std::array<int16_t, audio_samples> pcm;
    std::memcpy(pcm.data(), bytes, length);
    std::array<unsigned char, 1100> packet;
    int size = opus_encode(m_encoder, pcm.data(), audio_samples, packet.data(), packet.size());
    if (size <= 0)
        throw std::runtime_error("Opus encode failed");
    m_track->sendFrame(reinterpret_cast<const rtc::byte*>(packet.data()), size, rtc::FrameInfo(m_timestamp));
    m_timestamp += audio_samples;
}

static uint8_t component(int value)
{
    return static_cast<uint8_t>(std::clamp(value, 0, 255));
}

void Media::sendVideo(const uint8_t* bytes)
{
    if (!m_vp8Encoder.iface) {
        vpx_codec_enc_cfg_t config;
        auto* codec = vpx_codec_vp8_cx();
        if (vpx_codec_enc_config_default(codec, &config, 0) != VPX_CODEC_OK)
            throw std::runtime_error("VP8 configuration failed");
        config.g_w = frame_width;
        config.g_h = frame_height;
        config.g_timebase = { 1, 10 };
        config.g_lag_in_frames = 0;
        config.rc_end_usage = VPX_CBR;
        config.rc_target_bitrate = 240;
        config.kf_max_dist = 20;
        if (vpx_codec_enc_init(&m_vp8Encoder, codec, &config, 0) != VPX_CODEC_OK ||
            vpx_codec_control(&m_vp8Encoder, VP8E_SET_CPUUSED, 12) != VPX_CODEC_OK)
            throw std::runtime_error("VP8 encoder unavailable");
    }
    std::vector<uint8_t> pixels(frame_width * frame_height * 3 / 2);
    vpx_image_t image;
    if (!vpx_img_wrap(&image, VPX_IMG_FMT_I420, frame_width, frame_height, 1, pixels.data()))
        throw std::runtime_error("invalid VP8 input");
    for (unsigned y = 0; y < frame_height; ++y) {
        for (unsigned x = 0; x < frame_width; ++x, bytes += 4) {
            int r = bytes[0], g = bytes[1], b = bytes[2];
            image.planes[0][y * image.stride[0] + x] = component(16 + ((66*r + 129*g + 25*b + 128) >> 8));
            if ((x | y) & 1)
                continue;
            image.planes[1][y / 2 * image.stride[1] + x / 2] = component(128 + ((-38*r - 74*g + 112*b + 128) >> 8));
            image.planes[2][y / 2 * image.stride[2] + x / 2] = component(128 + ((112*r - 94*g - 18*b + 128) >> 8));
        }
    }
    if (vpx_codec_encode(&m_vp8Encoder, &image, m_timestamp, 1, 0, VPX_DL_REALTIME) != VPX_CODEC_OK)
        throw std::runtime_error("VP8 encode failed");
    vpx_codec_iter_t iter = nullptr;
    while (auto* packet = vpx_codec_get_cx_data(&m_vp8Encoder, &iter)) {
        if (packet->kind == VPX_CODEC_CX_FRAME_PKT)
            m_track->sendFrame(static_cast<const rtc::byte*>(packet->data.frame.buf), packet->data.frame.sz, rtc::FrameInfo(m_timestamp * 9000));
    }
    ++m_timestamp;
}

std::vector<uint8_t> Media::receive(unsigned& width, unsigned& height)
{
    width = height = 0;
    rtc::binary frame;
    {
        std::lock_guard guard(m_input->lock);
        if (m_input->frames.empty())
            return { };
        frame = std::move(m_input->frames.front());
        m_input->frames.pop_front();
    }
    auto* bytes = reinterpret_cast<const unsigned char*>(frame.data());
    if (!m_video) {
        if (!m_decoder) {
            int error;
            m_decoder = opus_decoder_create(48000, 1, &error);
            if (!m_decoder)
                throw std::runtime_error("Opus decoder unavailable");
        }
        std::array<int16_t, 5760> pcm;
        int samples = opus_decode(m_decoder, bytes, frame.size(), pcm.data(), pcm.size(), 0);
        if (samples <= 0)
            throw std::runtime_error("invalid Opus frame");
        std::vector<uint8_t> result(samples * sizeof(int16_t));
        std::memcpy(result.data(), pcm.data(), result.size());
        return result;
    }
    if (!m_vp8Decoder.iface && vpx_codec_dec_init(&m_vp8Decoder, vpx_codec_vp8_dx(), nullptr, 0) != VPX_CODEC_OK)
        throw std::runtime_error("VP8 decoder unavailable");
    if (vpx_codec_decode(&m_vp8Decoder, bytes, frame.size(), nullptr, VPX_DL_REALTIME) != VPX_CODEC_OK) {
        if (!m_track->requestKeyframe())
            throw std::runtime_error("VP8 keyframe request failed");
        return { };
    }
    vpx_codec_iter_t iter = nullptr;
    auto* image = vpx_codec_get_frame(&m_vp8Decoder, &iter);
    if (!image)
        return { };
    width = image->d_w;
    height = image->d_h;
    if (!width || !height || width > 1280 || height > 1280 || image->fmt != VPX_IMG_FMT_I420)
        throw std::runtime_error("invalid VP8 output");
    std::vector<uint8_t> pixels(width * height * 4);
    auto* out = pixels.data();
    for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            int luma = 298 * (image->planes[0][y * image->stride[0] + x] - 16) + 128;
            int u = image->planes[1][y / 2 * image->stride[1] + x / 2] - 128;
            int v = image->planes[2][y / 2 * image->stride[2] + x / 2] - 128;
            *out++ = component((luma + 409*v) >> 8);
            *out++ = component((luma - 100*u - 208*v) >> 8);
            *out++ = component((luma + 516*u) >> 8);
            *out++ = 255;
        }
    }
    return pixels;
}

}
