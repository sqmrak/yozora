#include "YozoraRTC.h"
#include <JavaScriptCore/JSTypedArray.h>
#include "YozoraRTCMedia.h"
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <stdexcept>

namespace {

using Channel = std::shared_ptr<rtc::DataChannel>;
using Connection = rtc::PeerConnection;
constexpr size_t max_message = 256 * 1024;
constexpr size_t max_channels = 32;

// network callbacks never touch JavaScriptCore or retain a page
struct Incoming {
    std::mutex lock;
    std::deque<Channel> channels;
    std::deque<rtc::Candidate> candidates;
    bool overflow { false };
};

using YozoraRTC::Direction;
using YozoraRTC::Media;

struct Peer {
    std::shared_ptr<Incoming> incoming = std::make_shared<Incoming>();
    std::shared_ptr<Connection> connection;
    std::map<int, Channel> channels;
    int next_channel { 1 };
    unsigned remote_candidates { 0 };
    std::string pending;
    std::array<std::unique_ptr<Media>, 2> media;
    unsigned sending { 0 };
    unsigned receiving { 0 };
};

struct Permission {
    yozora_rtc_request request { };
    int decision { 0 };
    bool started { false };
    std::deque<std::vector<uint8_t>> frames;
};

std::mutex permission_lock;
std::map<yozora_core*, std::array<Permission, 3>> permissions;

struct Page {
    yozora_core* core;
    std::string origin;
    JSObjectRef global;
    std::map<int, Peer> peers;
    int next_peer { 1 };
};

// only the core thread enters the bridge
std::map<yozora_core*, Page> pages;

JSValueRef text(JSContextRef context, const std::string& value)
{
    JSStringRef string = JSStringCreateWithUTF8CString(value.c_str());
    if (!string)
        throw std::invalid_argument("invalid UTF-8");
    auto result = JSValueMakeString(context, string);
    JSStringRelease(string);
    return result;
}

struct Arguments {
    JSContextRef context;
    size_t count;
    const JSValueRef* values;

    std::string string(size_t index, size_t limit = 4096) const
    {
        if (index >= count || !JSValueIsString(context, values[index]))
            throw std::invalid_argument("expected a string");
        JSStringRef input = JSValueToStringCopy(context, values[index], nullptr);
        size_t length = JSStringGetLength(input);
        if (length > limit) {
            JSStringRelease(input);
            throw std::length_error("string too long");
        }
        std::string result(length * 3 + 1, 0);
        size_t written = JSStringGetUTF8CString(input, result.data(), result.size());
        JSStringRelease(input);
        if (!written || written - 1 > limit)
            throw std::invalid_argument("invalid string");
        result.resize(written - 1);
        if (result.find('\0') != std::string::npos && limit != max_message)
            throw std::invalid_argument("embedded null");
        return result;
    }

    int number(size_t index, int low = 0, int high = 2147483647) const
    {
        if (index >= count || !JSValueIsNumber(context, values[index]))
            throw std::invalid_argument("expected a number");
        double value = JSValueToNumber(context, values[index], nullptr);
        if (!(value >= low && value <= high) || std::floor(value) != value)
            throw std::invalid_argument("invalid number");
        return static_cast<int>(value);
    }
};

int create_peer(Page& page, const Arguments& args)
{
    if (page.peers.size() >= 4 || page.next_peer > 65535 || args.count < 2 || args.count > 50 || (args.count - 2) % 3)
        throw std::length_error("peer or server limit");
    rtc::Configuration config;
    config.disableAutoNegotiation = true;
    config.maxMessageSize = max_message;
    if (args.number(1, 0, 1))
        config.iceTransportPolicy = rtc::TransportPolicy::Relay;
    for (size_t i = 2; i < args.count; i += 3) {
        auto url = args.string(i, 1024);
        if (url.find_first_of("@/\\ \r\n\t") != std::string::npos ||
            (url.find("stun:") && url.find("turn:")) || url.find("?transport=tcp") != std::string::npos)
            throw std::invalid_argument("unsupported ICE server");
        rtc::IceServer server(url);
        if (server.hostname.empty() || !server.port || server.relayType != rtc::IceServer::RelayType::TurnUdp)
            throw std::invalid_argument("invalid ICE server");
        if (server.type == rtc::IceServer::Type::Turn) {
            server.username = args.string(i + 1, 512);
            server.password = args.string(i + 2, 512);
        }
        config.iceServers.push_back(std::move(server));
    }
    Peer peer;
    peer.connection = std::make_shared<Connection>(config);
    std::weak_ptr<Incoming> weak = peer.incoming;
    peer.connection->onDataChannel([weak](Channel channel) {
        if (auto queue = weak.lock()) {
            std::lock_guard guard(queue->lock);
            if (queue->channels.size() < max_channels)
                queue->channels.push_back(std::move(channel));
            else
                queue->overflow = true;
        }
    });
    peer.connection->onLocalCandidate([weak](rtc::Candidate candidate) {
        if (auto queue = weak.lock()) {
            std::lock_guard guard(queue->lock);
            if (queue->candidates.size() < 128)
                queue->candidates.push_back(std::move(candidate));
            else
                queue->overflow = true;
        }
    });
    int id = page.next_peer++;
    page.peers.emplace(id, std::move(peer));
    return id;
}

JSObjectRef byte_array(JSContextRef ctx, const void* data, size_t size)
{
    auto array = JSObjectMakeTypedArray(ctx, kJSTypedArrayTypeUint8Array, size, nullptr);
    if (!array)
        throw std::bad_alloc();
    if (size) {
        void* bytes = JSObjectGetTypedArrayBytesPtr(ctx, array, nullptr);
        if (!bytes)
            throw std::bad_alloc();
        std::memcpy(bytes, data, size);
    }
    return array;
}

void attach(Peer& peer, unsigned kind, const std::string& mid, int payload, Direction direction)
{
    auto& media = peer.media[kind];
    if (!media)
        media = std::make_unique<Media>(kind == 1);
    media->attach(*peer.connection, mid, payload, direction);
}

void remote_description(Peer& peer, rtc::Description remote)
{
    if (!remote.fingerprint() || remote.mediaCount() < 1 || remote.mediaCount() > 3)
        throw std::invalid_argument("invalid remote SDP");
    unsigned kinds = 0;
    unsigned receiving = 0;
    for (int i = 0; i < remote.mediaCount(); ++i) {
        auto entry = remote.media(i);
        if (!std::holds_alternative<rtc::Description::Media*>(entry))
            continue;
        auto& section = *std::get<rtc::Description::Media*>(entry);
        if (section.isRemoved())
            continue;
        unsigned kind = section.type() == "video" ? 1 : 0;
        unsigned mask = 1u << kind;
        if ((kinds & mask) || (!kind && section.type() != "audio"))
            throw std::invalid_argument("unsupported media section");
        kinds |= mask;
        int payload = -1;
        for (int pt : section.payloadTypes()) {
            auto* mapping = section.rtpMap(pt);
            if (!mapping || pt < 0 || pt > 127)
                continue;
            if (kind ? (mapping->format == "VP8" && mapping->clockRate == 90000)
                     : ((mapping->format == "opus" || mapping->format == "OPUS") && mapping->clockRate == 48000)) {
                payload = pt;
                break;
            }
        }
        if (payload < 0)
            throw std::invalid_argument("no common codec");
        bool send = (peer.sending & mask) && (section.direction() == Direction::RecvOnly || section.direction() == Direction::SendRecv);
        bool receive = section.direction() == Direction::SendOnly || section.direction() == Direction::SendRecv;
        if (receive)
            receiving |= mask;
        auto direction = send ? (receive ? Direction::SendRecv : Direction::SendOnly)
                              : (receive ? Direction::RecvOnly : Direction::Inactive);
        attach(peer, kind, section.mid(), payload, direction);
    }
    peer.connection->setRemoteDescription(std::move(remote));
    peer.receiving = receiving;
}

JSValueRef invoke(Page& page, const Arguments& args)
{
    auto ctx = args.context;
    auto number = [ctx](double value) { return JSValueMakeNumber(ctx, value); };
    auto list = [ctx](std::initializer_list<JSValueRef> items) {
        return JSObjectMakeArray(ctx, items.size(), items.begin(), nullptr);
    };
    auto op = args.string(0, 20);
    if (op == "permission" || op == "ready" || op == "capture" || op == "stop") {
        int kind = args.number(1, 0, 2);
        std::vector<uint8_t> frame;
        int decision;
        {
            std::lock_guard guard(permission_lock);
            auto& permission = permissions[page.core][kind];
            if (op == "stop" && kind && permission.decision != -1)
                permission = Permission { };
            if (op == "permission" && !permission.request.id) {
                // answers from a previous document or another tab must never match
                static unsigned next = 0;
                if (!++next)
                    ++next;
                permission.request.id = next;
                permission.request.kind = kind;
                std::memcpy(permission.request.origin, page.origin.c_str(), page.origin.size() + 1);
            }
            decision = op == "ready" ? permission.started : permission.decision;
            if (op == "capture" && decision == 1 && !permission.frames.empty()) {
                frame = std::move(permission.frames.front());
                permission.frames.pop_front();
            }
        }
        if (!frame.empty())
            return byte_array(ctx, frame.data(), frame.size());
        return number(decision);
    }
    if (op == "create")
        return number(create_peer(page, args));
    int id = args.number(1);
    Peer& peer = page.peers.at(id);
    auto& pc = *peer.connection;
    auto none = JSValueMakeNull(ctx);
    if (op == "close") {
        page.peers.erase(id);
        return none;
    }
    if (op == "offer" || op == "answer" || op == "local" || op == "remote" || op == "add") {
        std::lock_guard guard(permission_lock);
        if (permissions[page.core][YOZORA_RTC_NETWORK].decision != 1)
            throw std::runtime_error("ICE permission required");
    }
    if (op == "tracks") {
        peer.sending = args.number(2, 0, 3);
        return none;
    }
    if (op == "media") {
        auto& media = peer.media[args.number(2, 0, 1)];
        return number(media && media->open());
    }
    if (op == "frame" || op == "read") {
        unsigned kind = args.number(2, 0, 1);
        auto& media = peer.media[kind];
        if (!media || !media->open())
            return none;
        if (op == "read") {
            unsigned width, height;
            auto bytes = media->receive(width, height);
            return bytes.empty() ? none : list({number(width), number(height), byte_array(ctx, bytes.data(), bytes.size())});
        }
        if (!(peer.sending & (1u << kind)) || args.count != 4 ||
            JSValueGetTypedArrayType(ctx, args.values[3], nullptr) != kJSTypedArrayTypeUint8Array)
            throw std::invalid_argument("expected media frame");
        auto array = JSValueToObject(ctx, args.values[3], nullptr);
        auto size = JSObjectGetTypedArrayByteLength(ctx, array, nullptr);
        if (JSObjectGetTypedArrayByteOffset(ctx, array, nullptr))
            throw std::invalid_argument("invalid media range");
        media->send(static_cast<const uint8_t*>(JSObjectGetTypedArrayBytesPtr(ctx, array, nullptr)), size);
        return none;
    }
    if (op == "offer" || op == "answer") {
        if (op == "offer") {
            unsigned receive = args.number(2, 0, 3);
            for (unsigned kind = 0; kind < 2; ++kind) {
                unsigned mask = 1u << kind;
                if ((peer.sending | receive) & mask)
                    attach(peer, kind, std::to_string(kind), kind ? 96 : 111,
                        peer.sending & mask ? Direction::SendRecv : Direction::RecvOnly);
            }
        }
        auto description = op == "offer" ? pc.createOffer() : pc.createAnswer();
        peer.pending = std::string(description);
        return text(ctx, peer.pending);
    }
    if (op == "local" || op == "remote") {
        auto type = args.string(2, 8);
        auto sdp = args.string(3, 65536);
        if (type != "offer" && type != "answer")
            throw std::invalid_argument("unsupported SDP type");
        if (op == "local") {
            if (peer.pending.empty() || sdp != peer.pending)
                throw std::invalid_argument("modified local description");
            pc.setLocalDescription(type == "offer" ? rtc::Description::Type::Offer : rtc::Description::Type::Answer);
            peer.pending.clear();
        } else {
            remote_description(peer, rtc::Description(sdp, type));
            peer.remote_candidates = 0;
            return number(peer.receiving);
        }
        return none;
    }
    if (op == "description") {
        auto description = pc.localDescription();
        return description ? text(ctx, std::string(*description)) : none;
    }
    if (op == "add") {
        if (peer.remote_candidates >= 128)
            throw std::length_error("too many candidates");
        pc.addRemoteCandidate(rtc::Candidate(args.string(2, 2048), args.string(3, 256)));
        ++peer.remote_candidates;
        return none;
    }
    if (op == "state")
        return list({number(int(pc.state())), number(int(pc.iceState())), number(int(pc.gatheringState()))});
    if (op == "event") {
        std::lock_guard guard(peer.incoming->lock);
        auto& queue = *peer.incoming;
        if (queue.overflow)
            throw std::length_error("ICE or channel queue full");
        if (!queue.candidates.empty()) {
            auto candidate = std::move(queue.candidates.front());
            queue.candidates.pop_front();
            return list({text(ctx, candidate.candidate()), text(ctx, candidate.mid())});
        }
        if (queue.channels.empty())
            return none;
        if (peer.channels.size() >= max_channels || peer.next_channel > 65535)
            throw std::length_error("channel limit");
        int key = peer.next_channel++;
        peer.channels.emplace(key, std::move(queue.channels.front()));
        queue.channels.pop_front();
        return number(key);
    }
    if (op == "channel") {
        if (peer.channels.size() >= max_channels || peer.next_channel > 65535)
            throw std::length_error("channel limit");
        rtc::DataChannelInit init;
        init.protocol = args.string(3);
        init.reliability.unordered = args.number(4, 0, 1);
        int retries = args.number(5, -1, 65535);
        int lifetime = args.number(6, -1, 65535);
        if (retries >= 0 && lifetime >= 0)
            throw std::invalid_argument("conflicting reliability options");
        if (retries >= 0)
            init.reliability.maxRetransmits = retries;
        if (lifetime >= 0)
            init.reliability.maxPacketLifeTime = std::chrono::milliseconds(lifetime);
        int stream = args.number(7, -1, 65534);
        init.negotiated = args.number(8, 0, 1);
        if (stream >= 0)
            init.id = stream;
        if (init.negotiated && !init.id)
            throw std::invalid_argument("missing stream id");
        int key = peer.next_channel++;
        peer.channels.emplace(key, pc.createDataChannel(args.string(2), init));
        return number(key);
    }
    int key = args.number(2);
    auto& channel = *peer.channels.at(key);
    if (op == "info") {
        auto r = channel.reliability();
        return list({text(ctx, channel.label()), text(ctx, channel.protocol()), number(!r.unordered),
            number(r.maxRetransmits ? int(*r.maxRetransmits) : -1),
            number(r.maxPacketLifeTime ? r.maxPacketLifeTime->count() : -1)});
    }
    if (op == "status") {
        auto stream = channel.stream();
        return list({number(channel.isOpen()), number(channel.isClosed()), number(stream ? int(*stream) : -1), number(channel.bufferedAmount())});
    }
    if (op == "end") {
        channel.close();
        peer.channels.erase(key);
        return none;
    }
    if (op == "send") {
        if (!channel.isOpen() || channel.bufferedAmount() >= 1024 * 1024 || args.count != 4)
            throw std::runtime_error("channel closed or full");
        if (JSValueIsString(ctx, args.values[3]))
            channel.send(args.string(3, max_message));
        else {
            if (JSValueGetTypedArrayType(ctx, args.values[3], nullptr) != kJSTypedArrayTypeUint8Array)
                throw std::invalid_argument("expected bytes");
            auto array = JSValueToObject(ctx, args.values[3], nullptr);
            size_t length = JSObjectGetTypedArrayByteLength(ctx, array, nullptr);
            if (length > max_message || JSObjectGetTypedArrayByteOffset(ctx, array, nullptr))
                throw std::length_error("invalid byte range");
            rtc::binary bytes(length);
            auto* source = JSObjectGetTypedArrayBytesPtr(ctx, array, nullptr);
            if (length && !source)
                throw std::invalid_argument("detached buffer");
            if (length)
                std::memcpy(bytes.data(), source, length);
            channel.send(std::move(bytes));
        }
        return number(channel.bufferedAmount());
    }
    if (op == "receive") {
        auto message = channel.receive();
        if (!message)
            return none;
        return std::visit([&](auto& data) -> JSValueRef {
            if (data.size() > max_message)
                throw std::length_error("message too large");
            auto array = byte_array(ctx, data.data(), data.size());
            return list({number(std::holds_alternative<std::string>(*message)), array});
        }, *message);
    }
    throw std::invalid_argument("unknown RTC operation");
}

JSValueRef call(JSContextRef ctx, JSObjectRef, JSObjectRef, size_t count, const JSValueRef values[], JSValueRef* exception)
{
    try {
        for (auto& entry : pages) {
            if (entry.second.global == JSContextGetGlobalObject(ctx))
                return invoke(entry.second, {ctx, count, values});
        }
        throw std::runtime_error("inactive page");
    } catch (const std::exception&) {
        auto message = text(ctx, "WebRTC operation failed");
        *exception = JSObjectMakeError(ctx, 1, &message, nullptr);
        return JSValueMakeUndefined(ctx);
    }
}
}

void yozora_rtc_forget(yozora_core* core)
{
    {
        std::lock_guard guard(permission_lock);
        permissions.erase(core);
    }
    pages.erase(core);
}

bool yozora_rtc_active(yozora_core* core)
{
    auto it = pages.find(core);
    return it != pages.end() && !it->second.peers.empty();
}

extern "C" int yozora_rtc_question(yozora_core* core, yozora_rtc_request* out)
{
    std::lock_guard guard(permission_lock);
    auto it = permissions.find(core);
    if (it != permissions.end()) {
        for (auto& permission : it->second) {
            if (permission.request.id && !permission.decision) {
                *out = permission.request;
                return 1;
            }
        }
    }
    return 0;
}

extern "C" void yozora_rtc_answer(yozora_core* core, unsigned id, int allow)
{
    std::lock_guard guard(permission_lock);
    auto it = permissions.find(core);
    if (it == permissions.end() || !id)
        return;
    for (auto& permission : it->second) {
        if (permission.request.id == id && !permission.decision)
            permission.decision = allow ? 1 : -1;
    }
}

extern "C" unsigned yozora_rtc_device(yozora_core* core, unsigned kind)
{
    std::lock_guard guard(permission_lock);
    auto it = permissions.find(core);
    if (it == permissions.end() || !kind || kind > YOZORA_RTC_CAMERA)
        return 0;
    const auto& permission = it->second[kind];
    return permission.decision == 1 ? permission.request.id : 0;
}

// capture threads carry only the request id, a page can disappear while a buffer is in flight
extern "C" void yozora_rtc_push(unsigned id, const void* data, size_t size)
{
    if (!id || !data)
        return;
    std::lock_guard guard(permission_lock);
    for (auto& entry : permissions) {
        for (auto& permission : entry.second) {
            if (permission.request.id != id || permission.decision != 1)
                continue;
            bool camera = permission.request.kind == YOZORA_RTC_CAMERA;
            if (size != (camera ? 320 * 240 * 4 : 960 * sizeof(int16_t)))
                return;
            if (permission.frames.size() >= (camera ? 1u : 6u))
                permission.frames.pop_front();
            const auto* bytes = static_cast<const uint8_t*>(data);
            permission.frames.emplace_back(bytes, bytes + size);
            permission.started = true;
            return;
        }
    }
}

extern "C" void yozora_rtc_device_failed(unsigned id)
{
    std::lock_guard guard(permission_lock);
    for (auto& entry : permissions) {
        for (auto& permission : entry.second) {
            if (id && permission.request.id == id) {
                permission.decision = -2;
                permission.frames.clear();
            }
        }
    }
}

void yozora_rtc_install(yozora_core* core, JSContextRef ctx, const char* origin)
{
    if (!origin || !*origin || std::strlen(origin) >= sizeof(yozora_rtc_request::origin))
        return;
    static const char script[] =
#include "yozora_rtc_script.inc"
    "("
#include "yozora_rtc_media_script.inc"
    ")"
    ;
    auto source = JSStringCreateWithUTF8CString(script);
    JSValueRef exception = nullptr;
    auto installer = JSEvaluateScript(ctx, source, nullptr, nullptr, 1, &exception);
    JSStringRelease(source);
    if (installer && JSValueIsObject(ctx, installer)) {
        auto function = JSValueToObject(ctx, installer, nullptr);
        JSValueRef bridge = JSObjectMakeFunctionWithCallback(ctx, nullptr, call);
        JSObjectCallAsFunction(ctx, function, nullptr, 1, &bridge, &exception);
        if (!exception) {
            pages.emplace(core, Page { core, origin, JSContextGetGlobalObject(ctx), { } });
            return;
        }
    }
    std::fprintf(stderr, "yozora: WebRTC installation failed\n");
}
