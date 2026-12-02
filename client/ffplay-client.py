#!/usr/bin/env python3
"""
OunceDVR Client (FFplay)

Usage:
    python ffplay-client.py <SWITCH_IP> [--bitrate 12] [--port 8080] [--audio-port 8081] [--no-audio]
"""

import argparse
import os
import sys
import threading
import time

from h264_player import (
    DEFAULT_AUDIO_PORT,
    DEFAULT_VIDEO_PORT,
    H264StreamPlayer,
    MAX_BITRATE_MBPS,
    MIN_BITRATE_MBPS,
    clamp_bitrate_mbps,
)

VOLUME_STEP = 5
BITRATE_STEP = 2


def start_terminal_keys(player: H264StreamPlayer, stop_event: threading.Event):
    if not sys.stdin.isatty():
        return None

    def _print_vol():
        if player.audio_player is None:
            return
        suffix = " (MUTED)" if player.audio_player.muted else ""
        print(f"\n[Audio] Vol: {player.audio_player.volume}%{suffix}", flush=True)

    def _handle_char(ch: str):
        if ch in ("[", "-"):
            br = player.adjustBitrate(-BITRATE_STEP)
            print(f"\n[Video] Bitrate -> {br} Mbps (1080p60)", flush=True)
        elif ch in ("]", "+", "="):
            br = player.adjustBitrate(BITRATE_STEP)
            print(f"\n[Video] Bitrate -> {br} Mbps (1080p60)", flush=True)
        elif ch in ("m", "M") and player.audio_player is not None:
            player.toggleMute()
            _print_vol()

    def _worker():
        if os.name == "nt":
            import msvcrt
            while not stop_event.is_set() and player.isRunning():
                if not msvcrt.kbhit():
                    time.sleep(0.03)
                    continue
                ch = msvcrt.getwch()
                if ch in ("\x00", "\xe0"):
                    code = msvcrt.getwch()
                    if code == "H" and player.audio_player is not None:
                        player.adjustVolume(VOLUME_STEP)
                        _print_vol()
                    elif code == "P" and player.audio_player is not None:
                        player.adjustVolume(-VOLUME_STEP)
                        _print_vol()
                elif ch == "\x03":
                    stop_event.set()
                    player.quit()
                    break
                else:
                    _handle_char(ch)
        else:
            import select
            import termios
            import tty
            fd = sys.stdin.fileno()
            old = termios.tcgetattr(fd)
            try:
                tty.setcbreak(fd)
                while not stop_event.is_set() and player.isRunning():
                    r, _, _ = select.select([sys.stdin], [], [], 0.05)
                    if not r:
                        continue
                    ch = sys.stdin.read(1)
                    if ch == "\x1b":
                        r2, _, _ = select.select([sys.stdin], [], [], 0.02)
                        if r2 and sys.stdin.read(1) == "[":
                            r3, _, _ = select.select([sys.stdin], [], [], 0.02)
                            if r3:
                                code = sys.stdin.read(1)
                                if code == "A" and player.audio_player is not None:
                                    player.adjustVolume(VOLUME_STEP)
                                    _print_vol()
                                elif code == "B" and player.audio_player is not None:
                                    player.adjustVolume(-VOLUME_STEP)
                                    _print_vol()
                    else:
                        _handle_char(ch)
            finally:
                termios.tcsetattr(fd, termios.TCSADRAIN, old)

    t = threading.Thread(target=_worker, daemon=True)
    t.start()
    return t


def main():
    parser = argparse.ArgumentParser(description="OunceDVR Client (FFplay)")
    parser.add_argument("ip", help="Switch 2 IP address (e.g. 192.168.1.50)")
    parser.add_argument("--bitrate", type=int, default=12, help=f"Initial bitrate in Mbps ({MIN_BITRATE_MBPS}-{MAX_BITRATE_MBPS}, default: 12)")
    parser.add_argument("--port", type=int, default=DEFAULT_VIDEO_PORT, help=f"Video TCP port (default: {DEFAULT_VIDEO_PORT})")
    parser.add_argument("--audio-port", type=int, default=DEFAULT_AUDIO_PORT, help=f"Audio TCP port (default: {DEFAULT_AUDIO_PORT})")
    parser.add_argument("--no-audio", action="store_true", help="Disable audio streaming")
    args = parser.parse_args()

    bitrate = clamp_bitrate_mbps(args.bitrate)
    audio_desc = "OFF" if args.no_audio else f"port {args.audio_port}"

    print("OunceDVR Client (FFplay)\n", flush=True)
    print(f"Target:   {args.ip}:{args.port} (Audio: {audio_desc})", flush=True)
    print(f"Video:    1080p60 @ {bitrate} Mbps", flush=True)
    print("Controls: [- / +] Bitrate +-2 Mbps | [Up / Down] Volume +-5% | [M] Mute | Ctrl+C Quit\n", flush=True)

    player = H264StreamPlayer(
        host=args.ip,
        port=args.port,
        audio=not args.no_audio,
        audio_port=args.audio_port,
        bitrate_mbps=bitrate,
        verbose=True,
    )
    stop_event = threading.Event()
    player.start()
    start_terminal_keys(player, stop_event)

    try:
        while player.isRunning() and not stop_event.is_set():
            time.sleep(0.1)
    except KeyboardInterrupt:
        print("\nInterrupted by user, shutting down...", flush=True)
    finally:
        stop_event.set()
        player.quit()
        print("Stream client closed.", flush=True)


if __name__ == "__main__":
    main()
