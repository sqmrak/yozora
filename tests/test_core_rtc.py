"""two peers in a Yozora page, no public signaling or ICE server"""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import ssl
import subprocess
import sys
import tempfile
import threading

ROOT = Path(__file__).resolve().parents[1]
PAGE = r"""<!doctype html><meta charset=utf-8><body><script>
(async () => {
    if (location.protocol === 'http:') {
        console.log('rtc insecure ' + typeof RTCPeerConnection);
        return;
    }
    if (location.search === '?camera') {
        for (let attempt = 0; attempt < 2; ++attempt) {
            try { await navigator.mediaDevices.getUserMedia({video: true}); }
            catch (error) {
                if (error.name === 'NotAllowedError') continue;
                throw error;
            }
            throw Error('camera allowed');
        }
        console.log('rtc denied');
        return;
    }
    const a = new RTCPeerConnection();
    if (location.search === '?deny') {
        a.createDataChannel('private');
        try { await a.createOffer(); }
        catch (error) {
            if (error.name === 'NotAllowedError') console.log('rtc denied');
        }
        a.close();
        return;
    }
    const b = new RTCPeerConnection();
    a.onicecandidate = e => b.addIceCandidate(e.candidate).catch(console.error);
    b.onicecandidate = e => a.addIceCandidate(e.candidate).catch(console.error);
    async function negotiate() {
        await a.setLocalDescription();
        await b.setRemoteDescription(a.localDescription);
        await b.setLocalDescription();
        await a.setRemoteDescription(b.localDescription);
    }
    if (location.search === '?audio') {
        const stream = await navigator.mediaDevices.getUserMedia({audio: true});
        const mic = stream.getAudioTracks()[0];
        a.addTrack(mic, stream);
        b.ontrack = ({track}) => {
            if (track.kind !== 'audio' || !track.muted) throw Error('audio not waiting for data');
            track.onunmute = () => {
                mic.stop();
                a.close();
                b.close();
                if (track.readyState === 'ended' && !stream.active) console.log('rtc audio ok');
            };
        };
        await negotiate();
        return;
    }
    if (location.search === '?media') {
        const canvas = document.createElement('canvas');
        canvas.width = 320;
        canvas.height = 240;
        const context = canvas.getContext('2d');
        context.fillStyle = 'red';
        context.fillRect(0, 0, 320, 240);
        const video = document.createElement('video');
        const stream = canvas.captureStream(10);
        a.addTrack(stream.getVideoTracks()[0], stream);
        b.ontrack = async event => {
            video.srcObject = event.streams[0];
            await video.play();
            const check = setInterval(() => {
                if (!video.poster.startsWith('data:image/')) return;
                clearInterval(check);
                const image = new Image();
                image.onload = () => {
                    context.drawImage(image, 0, 0);
                    const [r, g, blue] = context.getImageData(80, 60, 1, 1).data;
                    if (r > 200 && g < 50 && blue < 50) console.log('rtc video ok');
                    video.srcObject = null;
                    stream.getVideoTracks()[0].stop();
                    a.close();
                    b.close();
                };
                image.src = video.poster;
            }, 50);
        };
        await negotiate();
        return;
    }
    let rejected = false;
    try { await b.setRemoteDescription({type:'offer', sdp:'bad'}); }
    catch (e) { rejected = true; }
    if (!rejected || b.signalingState !== 'stable') throw Error('bad SDP accepted');
    const dc = a.createDataChannel('echo', {protocol:'test'});
    let text = false, binary = false;
    b.ondatachannel = ({channel}) => {
        if (channel.label !== 'echo' || channel.protocol !== 'test') throw Error('metadata');
        channel.onmessage = event => channel.send(event.data);
    };
    dc.onopen = () => {
        dc.send('тест\0ok');
        dc.send(new Uint8Array([9, 0, 128, 255, 7]).subarray(1, 4));
    };
    dc.onmessage = ({data}) => {
        if (data === 'тест\0ok') text = true;
        if (data instanceof ArrayBuffer && String(new Uint8Array(data)) === '0,128,255') binary = true;
        if (text && binary) {
            a.close();
            b.close();
            if (dc.readyState === 'closed') console.log('rtc echo ok');
        }
    };
    await a.setLocalDescription(await a.createOffer());
    await b.setRemoteDescription(a.localDescription);
    await b.setLocalDescription(await b.createAnswer());
    await a.setRemoteDescription(b.localDescription);
})().catch(error => console.error('rtc failed ' + error + ' ' + error.stack));
</script>"""


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        body = PAGE.encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def run(binary, directory, secure, case="echo"):
    cert = directory / "cert.pem"
    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        if secure:
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(cert, directory / "key.pem")
            server.socket = context.wrap_socket(server.socket, server_side=True)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        scheme = "https" if secure else "http"
        url = f"{scheme}://127.0.0.1:{server.server_port}/"
        actions = "wait:100"
        expected = "rtc insecure undefined"
        if secure:
            url += "?" + case
            actions = "wait:400;rtc-ask:1;wait:3500"
            expected = "rtc echo ok"
            if case in ("deny", "camera"):
                actions = "wait:400;rtc-ask:0;wait:400"
                expected = "rtc denied"
            elif case == "media":
                expected = "rtc video ok"
            elif case == "audio":
                actions = "wait:400;rtc-ask:1;rtc-silence;wait:400;rtc-ask:1;wait:1500;rtc-silence;wait:1200"
                expected = "rtc audio ok"
        try:
            result = subprocess.run([binary, ROOT / "app/fonts", cert, url, directory / "rtc.png", "320", "480"],
                                    text=True, capture_output=True, timeout=30,
                                    env=dict(os.environ, YOZORA_RENDER_ACTIONS=actions))
        finally:
            server.shutdown()
        if secure:
            assert f"WebRTC question from https://127.0.0.1:{server.server_port}" in result.stderr, result.stderr
        assert result.returncode == 0 and expected in result.stderr, result.stderr


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as name:
        directory = Path(name)
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                        "-subj", "/CN=localhost", "-addext", "subjectAltName=IP:127.0.0.1",
                        "-keyout", directory / "key.pem", "-out", directory / "cert.pem"], check=True, capture_output=True)
        run(sys.argv[1], directory, False)
        for case in ("deny", "camera", "echo", "media", "audio"):
            run(sys.argv[1], directory, True, case)
    print("rtc: HTTP isolation, permission denial, invalid SDP, text and binary echo, VP8 and Opus passed")
