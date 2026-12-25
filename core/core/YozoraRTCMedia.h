#pragma once

#include <rtc/peerconnection.hpp>
#include <opus.h>
#include <vpx/vpx_encoder.h>
#include <vpx/vpx_decoder.h>
#include <deque>
#include <mutex>

namespace YozoraRTC {

using Direction = rtc::Description::Direction;

class Media {
public:
    explicit Media(bool video) : m_video(video) { }
    ~Media();
    void attach(rtc::PeerConnection&, const std::string& mid, int payload, Direction);
    void send(const uint8_t*, size_t);
    std::vector<uint8_t> receive(unsigned& width, unsigned& height);
    bool attached() const { return !!m_track; }
    bool open() const { return m_track && m_track->isOpen(); }
    const std::string& mid() const { return m_mid; }
    int payload() const { return m_payload; }

private:
    struct Input {
        std::mutex lock;
        std::deque<rtc::binary> frames;
    };
    void sendVideo(const uint8_t*);
    bool m_video;
    int m_payload { -1 };
    std::string m_mid;
    uint32_t m_timestamp { 0 };
    std::shared_ptr<rtc::Track> m_track;
    std::shared_ptr<Input> m_input = std::make_shared<Input>();
    OpusEncoder* m_encoder { nullptr };
    OpusDecoder* m_decoder { nullptr };
    vpx_codec_ctx_t m_vp8Encoder { };
    vpx_codec_ctx_t m_vp8Decoder { };
};

}
