(function (call, emit, handlers) {
    "use strict";
    const devices = new Map(), outputs = new Map();
    const kinds = ["audio", "video"];
    const token = {};
    let next = 0, timer, audio;

    class MediaStreamTrack extends EventTarget {
        constructor(key, kind) {
            super();
            if (key !== token) throw new TypeError("Illegal constructor");
            this.kind = kind;
            this.id = "track-" + ++next;
            this.label = kind;
            this.enabled = true;
            this.readyState = "live";
            this.muted = false;
            this._listeners = new Set();
        }
        stop() {
            if (this.readyState === "ended") return;
            this.readyState = "ended";
            this._listeners.clear();
            const source = devices.get(this.kind);
            if (source && source.track === this) {
                devices.delete(this.kind);
                call("stop", source.device);
                if (!devices.size) { clearInterval(timer); timer = null; }
            }
            if (this._timer) clearInterval(this._timer);
        }
        _push(bytes, width, height) {
            if (this.enabled && this.readyState === "live")
                for (const listener of this._listeners) listener(bytes, width, height);
        }
    }
    handlers(MediaStreamTrack, ["ended", "mute", "unmute"]);

    class MediaStream extends EventTarget {
        constructor(tracks = []) {
            super();
            this.id = "stream-" + ++next;
            this._tracks = new Set();
            for (const track of tracks instanceof MediaStream ? tracks.getTracks() : tracks) this.addTrack(track);
        }
        get active() { return this.getTracks().some(track => track.readyState === "live"); }
        getTracks() { return Array.from(this._tracks); }
        getAudioTracks() { return this.getTracks().filter(track => track.kind === "audio"); }
        getVideoTracks() { return this.getTracks().filter(track => track.kind === "video"); }
        getTrackById(id) { return this.getTracks().find(track => track.id === id) || null; }
        addTrack(track) {
            if (!(track instanceof MediaStreamTrack)) throw new TypeError("Expected MediaStreamTrack");
            this._tracks.add(track);
        }
        removeTrack(track) { this._tracks.delete(track); }
    }

    function pump() {
        for (const {device, track} of devices.values()) {
            if (!call("ready", device)) continue;
            for (let i = 0; i < 6; ++i) {
                const frame = call("capture", device);
                if (typeof frame === "number") {
                    if (frame !== 1) {
                        track.stop();
                        emit(track, "ended");
                    }
                    break;
                }
                track._push(frame, 320, 240);
            }
        }
    }

    async function acquire(kind) {
        const device = kinds.indexOf(kind) + 1;
        if (devices.has(kind)) throw new DOMException("Device in use", "NotReadableError");
        const track = new MediaStreamTrack(token, kind);
        devices.set(kind, {device, track});
        try {
            for (let i = 0; i < 600; ++i) {
                if (track.readyState !== "live") throw new DOMException("Capture stopped", "AbortError");
                const decision = call("permission", device);
                if (decision === -1) throw new DOMException("Capture denied", "NotAllowedError");
                if (decision === -2) throw new DOMException("Capture unavailable", "NotReadableError");
                if (decision === 1 && call("ready", device)) {
                    if (!timer) timer = setInterval(pump, 20);
                    return track;
                }
                await new Promise(resolve => setTimeout(resolve, 100));
            }
            throw new DOMException("Capture timed out", "AbortError");
        } catch (error) {
            track.stop();
            throw error;
        }
    }

    async function getUserMedia(constraints) {
        if (!constraints || !(constraints.audio || constraints.video)) throw new TypeError("Missing constraints");
        const tracks = [];
        try {
            for (const kind of kinds) {
                if (!constraints[kind]) continue;
                if (typeof constraints[kind] === "object" && Object.values(constraints[kind]).some(value =>
                    value && typeof value === "object" && ("exact" in value || "min" in value || "max" in value)))
                    throw new DOMException("Unsupported required constraint", "OverconstrainedError");
                tracks.push(await acquire(kind));
            }
            return new MediaStream(tracks);
        } catch (error) {
            for (const track of tracks) track.stop();
            throw error;
        }
    }
    Object.defineProperty(navigator, "mediaDevices", {value: Object.assign(new EventTarget(), {getUserMedia}), configurable: true});
    for (const type of [MediaStream, MediaStreamTrack])
        Object.defineProperty(window, type.name, {value: type, configurable: true, writable: true});

    HTMLCanvasElement.prototype.captureStream = function (rate = 10) {
        if (!Number.isFinite(rate) || rate <= 0) throw new RangeError("Invalid frame rate");
        const track = new MediaStreamTrack(token, "video");
        const canvas = document.createElement("canvas");
        canvas.width = 320;
        canvas.height = 240;
        const context = canvas.getContext("2d");
        const copy = () => {
            context.drawImage(this, 0, 0, 320, 240);
            return new Uint8Array(context.getImageData(0, 0, 320, 240).data.buffer);
        };
        copy();
        track._timer = setInterval(() => {
            if (!track._listeners.size) return;
            try { track._push(copy(), 320, 240); }
            catch (error) {
                track.stop();
                emit(track, "ended");
                console.error("Canvas capture", error);
            }
        }, 1000 / Math.min(rate, 10));
        return new MediaStream([track]);
    };

    function attach(element, stream) {
        let canvas, context, time = 0;
        const unsubscribe = [];
        for (const track of stream.getTracks()) {
            const render = (bytes, width, height) => {
                if (track.kind === "video") {
                    if (!(element instanceof HTMLVideoElement)) return;
                    if (!canvas) {
                        canvas = document.createElement("canvas");
                        context = canvas.getContext("2d");
                    }
                    if (canvas.width !== width || canvas.height !== height) {
                        canvas.width = width;
                        canvas.height = height;
                    }
                    context.putImageData(new ImageData(new Uint8ClampedArray(bytes.buffer), width, height), 0, 0);
                    element.poster = canvas.toDataURL("image/jpeg", 0.8);
                } else if (!element.muted && element.volume > 0) {
                    if (!audio) audio = new AudioContext();
                    if (time > audio.currentTime + 0.25) return;
                    const pcm = new Int16Array(bytes.buffer);
                    const buffer = audio.createBuffer(1, pcm.length, 48000);
                    const samples = buffer.getChannelData(0);
                    for (let i = 0; i < pcm.length; ++i) samples[i] = pcm[i] * element.volume / 32768;
                    const node = audio.createBufferSource();
                    node.buffer = buffer;
                    node.connect(audio.destination);
                    time = Math.max(time, audio.currentTime);
                    node.start(time);
                    time += buffer.duration;
                }
            };
            track._listeners.add(render);
            unsubscribe.push(() => track._listeners.delete(render));
        }
        return () => { for (const remove of unsubscribe) remove(); };
    }

    const prototype = HTMLMediaElement.prototype;
    const provider = Object.getOwnPropertyDescriptor(prototype, "srcObject");
    const play = prototype.play, pause = prototype.pause;
    Object.defineProperty(prototype, "srcObject", {
        configurable: true,
        get() {
            const output = outputs.get(this);
            return output ? output.stream : provider ? provider.get.call(this) : null;
        },
        set(value) {
            if (outputs.has(this)) {
                this.pause();
                outputs.delete(this);
            }
            if (!(value instanceof MediaStream)) {
                if (provider) provider.set.call(this, value);
                return;
            }
            outputs.set(this, {stream: value});
            if (this.autoplay) this.play();
        }
    });
    prototype.play = function () {
        const output = outputs.get(this);
        if (!output) return play.call(this);
        if (!output.detach) output.detach = attach(this, output.stream);
        return audio && audio.state === "suspended" ? audio.resume() : Promise.resolve();
    };
    prototype.pause = function () {
        const output = outputs.get(this);
        if (!output) return pause.call(this);
        if (output.detach) output.detach();
        output.detach = null;
    };
    window.addEventListener("pagehide", () => {
        for (const {track} of devices.values()) track.stop();
        for (const element of outputs.keys()) element.pause();
        outputs.clear();
        if (audio) audio.close();
    });
    return {kinds, MediaStream, MediaStreamTrack, track: kind => new MediaStreamTrack(token, kind)};
})
