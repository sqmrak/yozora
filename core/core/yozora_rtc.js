(function (installMedia) { return function (call) {
    "use strict";
    const peers = new Map();
    const decoder = new TextDecoder();
    const states = ["new", "connecting", "connected", "disconnected", "failed", "closed"];
    const ice = ["new", "checking", "connected", "completed", "failed", "disconnected", "closed"];
    const gathering = ["new", "gathering", "complete"];
    let timer;

    function emit(target, type, fields) {
        const event = Object.assign(new Event(type), fields);
        target.dispatchEvent(event);
    }

    function handlers(type, names) {
        for (const name of names) {
            const values = new WeakMap();
            Object.defineProperty(type.prototype, "on" + name, {
                configurable: true, enumerable: true,
                get() { return values.get(this) || null; },
                set(fn) {
                    const old = values.get(this);
                    if (old) this.removeEventListener(name, old);
                    values.delete(this);
                    if (typeof fn === "function") {
                        values.set(this, fn);
                        this.addEventListener(name, fn);
                    }
                }
            });
        }
    }

    const media = installMedia(call, emit, handlers);

    class RTCSessionDescription {
        constructor({type, sdp = ""}) {
            if (!["offer", "answer", "pranswer", "rollback"].includes(type)) throw new TypeError("Invalid SDP type");
            this.type = type;
            this.sdp = String(sdp);
        }
        toJSON() { return {type: this.type, sdp: this.sdp}; }
    }

    function mediaIds(description) {
        return description.sdp.split(/^m=/m).slice(1).map(section => section.match(/^a=mid:([^\r\n]+)/m)?.[1]);
    }

    class RTCIceCandidate {
        constructor({candidate = "", sdpMid = null, sdpMLineIndex = null, usernameFragment = null} = {}) {
            this.candidate = String(candidate);
            this.sdpMid = sdpMid;
            this.sdpMLineIndex = sdpMLineIndex;
            this.usernameFragment = usernameFragment;
            const parts = this.candidate.split(/ +/);
            if (parts.length >= 8) {
                this.foundation = parts[0].replace(/^candidate:/, "");
                this.component = parts[1] === "1" ? "rtp" : "rtcp";
                this.protocol = parts[2].toLowerCase();
                this.priority = Number(parts[3]);
                this.address = parts[4];
                this.port = Number(parts[5]);
                this.type = parts[7];
            }
        }
        toJSON() {
            const {candidate, sdpMid, sdpMLineIndex, usernameFragment} = this;
            return {candidate, sdpMid, sdpMLineIndex, usernameFragment};
        }
    }

    class RTCDataChannel extends EventTarget {
        constructor(peer, key, negotiated) {
            super();
            const [label, protocol, ordered, retries, lifetime] = call("info", peer, key);
            this.label = label;
            this.protocol = protocol;
            this.ordered = !!ordered;
            this.maxRetransmits = retries < 0 ? null : retries;
            this.maxPacketLifeTime = lifetime < 0 ? null : lifetime;
            this.negotiated = negotiated;
            this.id = null;
            this.binaryType = "arraybuffer";
            this.bufferedAmount = this.bufferedAmountLowThreshold = 0;
            this.readyState = "connecting";
            this._peer = peer;
            this._key = key;
        }
        send(data) {
            if (this.readyState !== "open") throw new DOMException("Channel is not open", "InvalidStateError");
            if (ArrayBuffer.isView(data)) data = new Uint8Array(data.buffer, data.byteOffset, data.byteLength).slice();
            else if (data instanceof ArrayBuffer) data = new Uint8Array(data);
            else if (typeof data !== "string") throw new TypeError("Expected text or bytes");
            this.bufferedAmount = call("send", this._peer, this._key, data);
        }
        close() {
            if (this.readyState === "closed") return;
            const owner = peers.get(this._peer);
            if (owner && owner._channels.delete(this._key)) call("end", this._peer, this._key);
            this.readyState = "closed";
            emit(this, "close");
        }
        _poll() {
            const [open, closed, id, amount] = call("status", this._peer, this._key);
            this.id = id < 0 ? null : id;
            const previous = this.bufferedAmount;
            this.bufferedAmount = amount;
            if (previous > this.bufferedAmountLowThreshold && amount <= this.bufferedAmountLowThreshold)
                emit(this, "bufferedamountlow");
            if (open && this.readyState === "connecting") {
                this.readyState = "open";
                emit(this, "open");
            }
            for (let i = 0; i < 16 && this.readyState === "open"; ++i) {
                const message = call("receive", this._peer, this._key);
                if (!message) break;
                const [string, bytes] = message;
                const data = string ? decoder.decode(bytes) : this.binaryType === "blob" ? new Blob([bytes]) : bytes.buffer;
                this.dispatchEvent(new MessageEvent("message", {data}));
            }
            if (closed) this.close();
        }
    }
    handlers(RTCDataChannel, ["open", "message", "close", "error", "bufferedamountlow"]);

    function poll() {
        for (const pc of Array.from(peers.values())) {
            if (pc.signalingState === "closed") continue;
            try { pc._poll(); }
            catch (error) {
                console.error("WebRTC", error);
                pc.close();
            }
        }
    }

    class RTCPeerConnection extends EventTarget {
        constructor(configuration = {}) {
            super();
            const servers = [];
            for (const server of configuration.iceServers || []) {
                const urls = Array.isArray(server.urls) ? server.urls : [server.urls];
                for (const url of urls) {
                    if (servers.length >= 48) throw new RangeError("Too many ICE servers");
                    servers.push(url, server.username || "", server.credential || "");
                }
            }
            const policy = configuration.iceTransportPolicy || "all";
            if (policy !== "relay" && policy !== "all") throw new TypeError("Invalid ICE policy");
            this._id = call("create", +(policy === "relay"), ...servers);
            this._channels = new Map();
            this._senders = [];
            this._receivers = [];
            this._stream = new media.MediaStream();
            this.localDescription = this.remoteDescription = null;
            this.connectionState = this.iceGatheringState = this.iceConnectionState = "new";
            this.signalingState = "stable";
            this._negotiated = false;
            peers.set(this._id, this);
            if (peers.size === 1) timer = setInterval(poll, 25);
        }
        _check(state) {
            if (!peers.has(this._id) || (state && this.signalingState !== state))
                throw new DOMException("Invalid signaling state", "InvalidStateError");
        }
        getSenders() { return this._senders.slice(); }
        getReceivers() { return this._receivers.slice(); }
        _syncTracks() {
            let mask = 0;
            for (const sender of this._senders) mask |= 1 << media.kinds.indexOf(sender.track.kind);
            call("tracks", this._id, mask);
        }
        addTrack(track) {
            this._check();
            if (!(track instanceof media.MediaStreamTrack)) throw new TypeError("Expected MediaStreamTrack");
            if (this._senders.some(sender => sender.track.kind === track.kind))
                throw new DOMException("Duplicate track kind", "NotSupportedError");
            const kind = media.kinds.indexOf(track.kind);
            const send = bytes => {
                if (call("media", this._id, kind)) call("frame", this._id, kind, bytes);
            };
            const sender = {track, _send: send};
            track._listeners.add(send);
            this._senders.push(sender);
            this._syncTracks();
            setTimeout(() => {
                if (this.signalingState === "stable" && !this.localDescription) emit(this, "negotiationneeded");
            }, 0);
            return sender;
        }
        removeTrack(sender) {
            this._check();
            const index = this._senders.indexOf(sender);
            if (index < 0) return;
            this._senders.splice(index, 1);
            sender.track._listeners.delete(sender._send);
            this._syncTracks();
        }
        createDataChannel(label, options = {}) {
            this._check();
            const key = call("channel", this._id, String(label), options.protocol || "", +(options.ordered === false),
                options.maxRetransmits ?? -1, options.maxPacketLifeTime ?? -1, options.id ?? -1, +!!options.negotiated);
            const channel = new RTCDataChannel(this._id, key, !!options.negotiated);
            this._channels.set(key, channel);
            if (this._channels.size === 1 && !this._negotiated) {
                setTimeout(() => {
                    if (this.signalingState === "stable" && !this.localDescription && this._channels.size)
                        emit(this, "negotiationneeded");
                }, 0);
            }
            return channel;
        }
        async _permission() {
            for (let i = 0; i < 600; ++i) {
                this._check();
                const decision = call("permission", 0);
                if (decision === 1) return;
                if (decision < 0) break;
                await new Promise(resolve => setTimeout(resolve, 100));
            }
            throw new DOMException("WebRTC permission denied", "NotAllowedError");
        }
        async createOffer(options = {}) {
            await this._permission();
            this._check("stable");
            return {type: "offer", sdp: call("offer", this._id, (options.offerToReceiveAudio ? 1 : 0) | (options.offerToReceiveVideo ? 2 : 0))};
        }
        async createAnswer() {
            this._check("have-remote-offer");
            return {type: "answer", sdp: call("answer", this._id)};
        }
        async setLocalDescription(input) {
            if (!input) input = await (this.signalingState === "have-remote-offer" ? this.createAnswer() : this.createOffer());
            const description = new RTCSessionDescription(input);
            this._check(description.type === "offer" ? "stable" : "have-remote-offer");
            call("local", this._id, description.type, description.sdp);
            description.sdp = call("description", this._id);
            this.localDescription = description;
            this.signalingState = description.type === "offer" ? "have-local-offer" : "stable";
            this._negotiated = true;
            emit(this, "signalingstatechange");
        }
        async setRemoteDescription(input) {
            const description = new RTCSessionDescription(input);
            await this._permission();
            this._check(description.type === "offer" ? "stable" : "have-local-offer");
            const mask = call("remote", this._id, description.type, description.sdp);
            this.remoteDescription = description;
            const added = [];
            for (const [index, kind] of media.kinds.entries()) {
                if (!(mask & (1 << index)) || this._receivers.some(receiver => receiver.track.kind === kind)) continue;
                const track = media.track(kind);
                track.muted = true;
                const receiver = {track};
                this._receivers.push(receiver);
                this._stream.addTrack(track);
                added.push(receiver);
            }
            this.signalingState = description.type === "offer" ? "have-remote-offer" : "stable";
            emit(this, "signalingstatechange");
            for (const receiver of added)
                emit(this, "track", {receiver, track: receiver.track, streams: [this._stream]});
        }
        async addIceCandidate(input) {
            this._check();
            if (!this.remoteDescription) throw new DOMException("Missing remote description", "InvalidStateError");
            if (!input || input.candidate === "") return;
            const mids = mediaIds(this.remoteDescription);
            const mid = input.sdpMid ?? mids[input.sdpMLineIndex];
            if (mid == null && input.sdpMLineIndex == null) throw new TypeError("Missing media section");
            if (!mids.includes(mid)) throw new DOMException("Unknown media section", "OperationError");
            call("add", this._id, input.candidate, mid);
        }
        _poll() {
            const [state, transport, progress] = call("state", this._id);
            for (const [name, value] of [["connectionState", states[state]], ["iceConnectionState", ice[transport]]]) {
                if (this[name] === value) continue;
                this[name] = value;
                emit(this, name.toLowerCase() + "change");
                if (!peers.has(this._id)) return;
            }
            for (let i = 0; i < 160; ++i) {
                const item = call("event", this._id);
                if (item === null) break;
                if (typeof item === "number") {
                    const channel = new RTCDataChannel(this._id, item, false);
                    this._channels.set(item, channel);
                    emit(this, "datachannel", {channel});
                } else {
                    if (this.localDescription) this.localDescription.sdp = call("description", this._id);
                    const index = mediaIds(this.localDescription).indexOf(item[1]);
                    emit(this, "icecandidate", {candidate: new RTCIceCandidate({
                        candidate: item[0], sdpMid: item[1], sdpMLineIndex: index < 0 ? null : index
                    })});
                }
                if (!peers.has(this._id)) return;
            }
            if (this.iceGatheringState !== gathering[progress]) {
                this.iceGatheringState = gathering[progress];
                if (this.localDescription) this.localDescription.sdp = call("description", this._id);
                emit(this, "icegatheringstatechange");
                if (progress === 2 && peers.has(this._id)) emit(this, "icecandidate", {candidate: null});
            }
            for (const channel of this._channels.values()) channel._poll();
            for (const {track} of this._receivers) {
                const index = media.kinds.indexOf(track.kind);
                for (let n = 0; n < (index ? 1 : 4) && peers.has(this._id); ++n) {
                    const frame = call("read", this._id, index);
                    if (!frame) break;
                    if (track.muted) {
                        track.muted = false;
                        emit(track, "unmute");
                    }
                    track._push(frame[2], frame[0], frame[1]);
                }
            }
        }
        close() {
            if (!peers.delete(this._id)) return;
            for (const sender of this._senders) sender.track._listeners.delete(sender._send);
            for (const {track} of this._receivers) {
                track.stop();
                emit(track, "ended");
            }
            call("close", this._id);
            if (!peers.size) clearInterval(timer);
            this.signalingState = this.connectionState = this.iceConnectionState = "closed";
            for (const channel of this._channels.values()) channel.close();
            this._channels.clear();
        }
    }
    handlers(RTCPeerConnection, ["track", "datachannel", "icecandidate", "negotiationneeded", "connectionstatechange",
        "iceconnectionstatechange", "icegatheringstatechange", "signalingstatechange"]);
    for (const type of [RTCPeerConnection, RTCSessionDescription, RTCIceCandidate, RTCDataChannel])
        Object.defineProperty(window, type.name, {value: type, configurable: true, writable: true});
    window.addEventListener("pagehide", () => {
        for (const peer of Array.from(peers.values())) peer.close();
    });
}; })
