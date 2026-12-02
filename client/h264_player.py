#!/usr/bin/env python3
"""
Shared Switch 2 H.264 + PCM Audio streaming engine for OunceDVR clients.

Wire protocol (TCP port 8080, little-endian):
  switch --> client:
    <II : magic ("SW2H" = 0x53573248, "SW2K" = 0x5357324B keepalive), payload_size
    bytes[payload_size] : raw Annex-B H.264 NAL units
  client --> switch:
    <IHHII : magic ("SW2C" = 0x53573243), width (1280/1920), height (720/1080),
             bitrate_bps (1_000_000..25_000_000), flags (bit 0 = force restart)
"""

import array
import socket
import struct
import subprocess
import threading
import time

try:
    import numpy as np
except ImportError:
    np = None

DEFAULT_VIDEO_PORT = 8080
DEFAULT_AUDIO_PORT = 8081

HDR_FMT = "<II"
HDR_SIZE = struct.calcsize(HDR_FMT)
CTRL_FMT = "<IHHII"

STREAM_H264_MAGIC = 0x53573248  # "SW2H"
STREAM_KEEP_MAGIC = 0x5357324B  # "SW2K"
STREAM_CTRL_MAGIC = 0x53573243  # "SW2C"
AUDIO_MAGIC       = 0x53573241  # "SW2A"

MAX_PKT_SIZE  = 1 * 1024 * 1024  # 1 MB safety cap (module caps at 512 KB)
MAX_AUDIO_PKT = 65536
MIN_BITRATE_MBPS = 2
MAX_BITRATE_MBPS = 24
STREAM_WIDTH  = 1920
STREAM_HEIGHT = 1080


def clamp_bitrate_mbps(mbps: int) -> int:
    return max(MIN_BITRATE_MBPS, min(MAX_BITRATE_MBPS, int(round(mbps))))

def clamp_volume(volume: int) -> int:
    return max(0, min(100, int(round(volume))))

def recv_into_exact(sock: socket.socket, view: memoryview, n: int) -> None:
    pos = 0
    while pos < n:
        nbytes = sock.recv_into(view[pos:n], n - pos)
        if nbytes == 0:
            raise ConnectionResetError("Connection closed by Switch")
        pos += nbytes

class AudioPlayer:
    def __init__(self, volume: int = 100, muted: bool = False, verbose: bool = True):
        self.muted = bool(muted)
        self.volume = clamp_volume(volume)
        self.verbose = verbose
        self.proc = None
        self.missing_ffplay = False
        self._lock = threading.Lock()
        self._silence = bytes(MAX_AUDIO_PKT)

    def set_volume(self, volume: int) -> int:
        self.volume = clamp_volume(volume)
        return self.volume

    def adjust_volume(self, delta: int) -> int:
        self.volume = clamp_volume(self.volume + delta)
        return self.volume

    def _scale_pcm(self, view: memoryview, pkt_size: int, vol: int) -> bytes:
        if np is not None:
            samples = np.frombuffer(view[:pkt_size], dtype=np.int16)
            return ((samples.astype(np.int32) * vol) // 100).astype(np.int16).tobytes()
        samples = array.array("h")
        samples.frombytes(view[:pkt_size])
        for i in range(len(samples)):
            samples[i] = (samples[i] * vol) // 100
        return samples.tobytes()

    def _ensure_proc(self):
        with self._lock:
            if self.missing_ffplay:
                return None
            if self.proc is not None and self.proc.poll() is None:
                return self.proc
            try:
                self.proc = subprocess.Popen(
                    ["ffplay", "-nodisp", "-loglevel", "error",
                     "-f", "s16le", "-ar", "48000", "-ac", "2",
                     "-fflags", "nobuffer", "-flags", "low_delay",
                     "-probesize", "32", "-analyzeduration", "0", "-i", "-"],
                    stdin=subprocess.PIPE,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                )
                return self.proc
            except FileNotFoundError:
                if self.verbose:
                    print("\n[Audio] ffplay not found in PATH; continuing with video only.", flush=True)
                self.missing_ffplay = True
                return None

    def feed(self, pcm_view: memoryview, pkt_size: int) -> bool:
        p = self._ensure_proc()
        if p is None:
            return False
        vol = self.volume
        if self.muted or vol <= 0:
            out = self._silence[:pkt_size]
        elif vol >= 100:
            out = pcm_view[:pkt_size]
        else:
            out = self._scale_pcm(pcm_view, pkt_size, vol)
        try:
            p.stdin.write(out)
            p.stdin.flush()
            return True
        except (BrokenPipeError, OSError):
            self.stop()
            return False

    def stop(self) -> None:
        with self._lock:
            p = self.proc
            self.proc = None
        if p is not None:
            try:
                if p.stdin:
                    p.stdin.close()
            except Exception:
                pass
            if p.poll() is None:
                try:
                    p.terminate()
                except Exception:
                    pass


class TcpAudioReceiver:
    def __init__(self, ip: str, port: int, audio_player: AudioPlayer, verbose: bool = True):
        self.ip = ip
        self.port = port
        self.audio_player = audio_player
        self.verbose = verbose
        self.running = True
        self._sock_lock = threading.Lock()
        self._sock = None
        self.thread = threading.Thread(target=self._worker, daemon=True)
        self.thread.start()

    def _worker(self) -> None:
        hdr_buf = bytearray(HDR_SIZE)
        hdr_view = memoryview(hdr_buf)
        pcm_buf = bytearray(MAX_AUDIO_PKT)
        pcm_view = memoryview(pcm_buf)

        while self.running:
            sock = None
            while self.running and sock is None:
                try:
                    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
                    s.settimeout(2.0)
                    s.connect((self.ip, self.port))
                    s.settimeout(5.0)
                    sock = s
                    with self._sock_lock:
                        self._sock = s
                    if self.verbose:
                        print(f"\n[Audio] Connected to {self.ip}:{self.port} (48kHz stereo PCM)", flush=True)
                except Exception:
                    time.sleep(0.5)

            if not self.running or sock is None:
                break

            try:
                while self.running:
                    recv_into_exact(sock, hdr_view, HDR_SIZE)
                    magic, pkt_size = struct.unpack(HDR_FMT, hdr_buf)
                    if magic != AUDIO_MAGIC or pkt_size == 0 or pkt_size > MAX_AUDIO_PKT:
                        break
                    recv_into_exact(sock, pcm_view, pkt_size)
                    if not self.audio_player.feed(pcm_view, pkt_size):
                        if self.audio_player.missing_ffplay:
                            self.running = False
                        break
            except (ConnectionResetError, ConnectionError, BrokenPipeError, OSError, socket.timeout):
                pass
            finally:
                self.audio_player.stop()
                with self._sock_lock:
                    s = self._sock
                    self._sock = None
                if s is not None:
                    try:
                        s.close()
                    except Exception:
                        pass

    def stop(self) -> None:
        self.running = False
        with self._sock_lock:
            s = self._sock
            self._sock = None
        if s is not None:
            try:
                s.close()
            except Exception:
                pass
        self.audio_player.stop()

# H.264 + audio player backed by ffplay with live bitrate control
class H264StreamPlayer:
    def __init__(
        self,
        host: str,
        port: int = DEFAULT_VIDEO_PORT,
        audio: bool = True,
        audio_port: int = DEFAULT_AUDIO_PORT,
        volume: int = 100,
        muted: bool = False,
        bitrate_mbps: int = 12,
        verbose: bool = True,
    ):
        self.host = host
        self.port = int(port)
        self.audio_enabled = bool(audio)
        self.audio_port = int(audio_port)
        self.verbose = verbose

        self.width = STREAM_WIDTH
        self.height = STREAM_HEIGHT
        self.bitrate_mbps = clamp_bitrate_mbps(bitrate_mbps)

        self.audio_player = AudioPlayer(volume=volume, muted=muted, verbose=verbose) if self.audio_enabled else None
        self._audio_rx = None

        self._running = False
        self._stop_event = threading.Event()
        self._sock_lock = threading.Lock()
        self._sock = None
        self._ffplay = None
        self._thread = None

    def start(self) -> None:
        if self._running:
            return
        self._running = True
        self._stop_event.clear()
        if self.audio_player is not None:
            self._audio_rx = TcpAudioReceiver(self.host, self.audio_port, self.audio_player, verbose=self.verbose)
        self._thread = threading.Thread(target=self._worker, daemon=True)
        self._thread.start()

    def isRunning(self) -> bool:
        return self._running and not self._stop_event.is_set()

    def setVolume(self, volume: int) -> int:
        if self.audio_player is not None:
            return self.audio_player.set_volume(volume)
        return 0

    def adjustVolume(self, delta: int) -> int:
        if self.audio_player is not None:
            return self.audio_player.adjust_volume(delta)
        return 0

    def toggleMute(self) -> bool:
        if self.audio_player is not None:
            self.audio_player.muted = not self.audio_player.muted
            return self.audio_player.muted
        return True

    def _send_control_locked(self, sock: socket.socket, force: bool = False) -> bool:
        pkt = struct.pack(
            CTRL_FMT,
            STREAM_CTRL_MAGIC,
            self.width,
            self.height,
            self.bitrate_mbps * 1_000_000,
            1 if force else 0,
        )
        try:
            sock.sendall(pkt)
            return True
        except OSError:
            return False

    def sendConfig(self, bitrate_mbps: int = None, force: bool = False) -> None:
        if bitrate_mbps is not None:
            self.bitrate_mbps = clamp_bitrate_mbps(bitrate_mbps)
        with self._sock_lock:
            sock = self._sock
            if sock is not None:
                self._send_control_locked(sock, force=force)

    def setBitrate(self, mbps: int) -> int:
        val = clamp_bitrate_mbps(mbps)
        self.sendConfig(bitrate_mbps=val)
        return val

    def adjustBitrate(self, delta_mbps: int) -> int:
        return self.setBitrate(self.bitrate_mbps + delta_mbps)

    def _launch_ffplay(self):
        title = f"OunceDVR ({self.host}:{self.port})"
        return subprocess.Popen(
            ["ffplay", "-f", "h264", "-fflags", "nobuffer", "-flags", "low_delay",
             "-framedrop", "-probesize", "32", "-analyzeduration", "0",
             "-vf", "setpts=0", "-window_title", title, "-i", "-"],
            stdin=subprocess.PIPE,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )

    def _stop_ffplay(self) -> None:
        p = self._ffplay
        self._ffplay = None
        if p is not None:
            try:
                if p.stdin:
                    p.stdin.close()
            except Exception:
                pass
            if p.poll() is None:
                try:
                    p.terminate()
                except Exception:
                    pass

    def _worker(self) -> None:
        hdr_buf = bytearray(HDR_SIZE)
        hdr_view = memoryview(hdr_buf)
        pkt_buf = bytearray(MAX_PKT_SIZE)
        pkt_view = memoryview(pkt_buf)

        try:
            while self._running and not self._stop_event.is_set():
                sock = None
                attempt = 0
                while self._running and not self._stop_event.is_set() and sock is None:
                    attempt += 1
                    try:
                        if self.verbose:
                            if attempt == 1:
                                print(f"Connecting to Switch 2 ({self.host}:{self.port})...", end="", flush=True)
                            else:
                                print(".", end="", flush=True)
                        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 * 1024 * 1024)
                        s.settimeout(2.0)
                        s.connect((self.host, self.port))
                        s.settimeout(5.0)
                        with self._sock_lock:
                            self._sock = s
                            self._send_control_locked(s, force=False)
                        sock = s
                        if self.verbose:
                            print(
                                f" Connected! ({self.width}x{self.height} @ {self.bitrate_mbps} Mbps) [Attempt {attempt}]",
                                flush=True,
                            )
                    except Exception:
                        time.sleep(0.5)

                if not self._running or self._stop_event.is_set() or sock is None:
                    break

                stat_time = time.time()
                ok_pkts = 0
                total_bytes = 0
                last_pkt_size = 0
                waiting_logged = False

                try:
                    while self._running and not self._stop_event.is_set():
                        if self._ffplay is not None and self._ffplay.poll() is not None:
                            if self.verbose:
                                print("\nffplay window closed by user.", flush=True)
                            self._running = False
                            self._stop_event.set()
                            break

                        try:
                            recv_into_exact(sock, hdr_view, HDR_SIZE)
                        except (ConnectionResetError, ConnectionError, OSError, socket.timeout) as e:
                            if self._running and self.verbose:
                                print(f"\n[Connection interrupted: {e}. Reconnecting...]", flush=True)
                            break

                        magic, pkt_size = struct.unpack(HDR_FMT, hdr_buf)

                        if magic == STREAM_KEEP_MAGIC:
                            if self.verbose and not waiting_logged and ok_pkts == 0:
                                print("Waiting for hooked Switch 2 game video...", flush=True)
                                waiting_logged = True
                            continue

                        if magic != STREAM_H264_MAGIC or pkt_size == 0 or pkt_size > MAX_PKT_SIZE:
                            if self.verbose:
                                print(f"\n[Stream desync: magic=0x{magic:08x}, size={pkt_size}. Reconnecting...]", flush=True)
                            break

                        try:
                            recv_into_exact(sock, pkt_view, pkt_size)
                        except (ConnectionResetError, ConnectionError, OSError, socket.timeout) as e:
                            if self._running and self.verbose:
                                print(f"\n[Connection interrupted during payload: {e}. Reconnecting...]", flush=True)
                            break

                        if self._ffplay is None:
                            try:
                                self._ffplay = self._launch_ffplay()
                            except FileNotFoundError:
                                if self.verbose:
                                    print("\n[Error] ffplay not found in PATH.", flush=True)
                                self._running = False
                                self._stop_event.set()
                                break

                        try:
                            self._ffplay.stdin.write(pkt_view[:pkt_size])
                            self._ffplay.stdin.flush()
                            ok_pkts += 1
                            total_bytes += pkt_size
                            last_pkt_size = pkt_size
                            waiting_logged = False
                        except (BrokenPipeError, IOError):
                            if self.verbose:
                                print("\nffplay window closed by user.", flush=True)
                            self._running = False
                            self._stop_event.set()
                            break

                        now = time.time()
                        elapsed = now - stat_time
                        if elapsed >= 1.0:
                            fps = ok_pkts / elapsed
                            mbps = (total_bytes * 8) / (elapsed * 1_000_000)
                            if self.verbose:
                                print(
                                    f"H.264 ({self.width}x{self.height} target {self.bitrate_mbps}M): "
                                    f"{fps:.1f} pkt/s | Last: {last_pkt_size / 1024:.1f} KB | {mbps:.1f} Mbps",
                                    flush=True,
                                )
                            ok_pkts = 0
                            total_bytes = 0
                            stat_time = now
                finally:
                    with self._sock_lock:
                        s = self._sock
                        self._sock = None
                    if s is not None:
                        try:
                            s.close()
                        except Exception:
                            pass
        finally:
            self._running = False
            self._stop_event.set()
            self._stop_ffplay()
            if self._audio_rx is not None:
                self._audio_rx.stop()
                self._audio_rx = None

    def quit(self) -> None:
        self._running = False
        self._stop_event.set()
        with self._sock_lock:
            s = self._sock
            self._sock = None
        if s is not None:
            try:
                s.close()
            except Exception:
                pass
        if self._audio_rx is not None:
            self._audio_rx.stop()
            self._audio_rx = None
        self._stop_ffplay()
        if self._thread is not None and self._thread.is_alive() and threading.current_thread() is not self._thread:
            self._thread.join(timeout=2.0)
