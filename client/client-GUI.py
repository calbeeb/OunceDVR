from h264_player import H264StreamPlayer, MIN_BITRATE_MBPS, MAX_BITRATE_MBPS
import customtkinter as ctk
from tkinter import IntVar, PhotoImage, TclError
import sys
from os import path, environ
import re

VERSION = "v0.5"


def resourcePath(relative):
    return path.join(environ.get("_MEIPASS2", path.abspath(".")), relative)

class App(ctk.CTk):
    def __init__(self):
        super().__init__()
        self.geometry("740x400")
        self.player = None
        self._bitrate_after_id = None
        self.protocol("WM_DELETE_WINDOW", self._onClose)
        self.title("OunceDVR {}".format(VERSION))
        self.setIcon()

        self.tabContainer = ctk.CTkTabview(master=self)
        self.tabContainer.pack(padx=20, pady=20, fill="both", expand=True)
        self.clientTab = self.tabContainer.add("Client Options") # settings passed when creating client instance live here
        self.streamControls = self.tabContainer.add("Stream Controls") # settings changed whilst client instance is running live here

        # client startup options
        ctk.CTkLabel(master=self.clientTab, text="Console IP:").grid(row=0, column=0, sticky="e", padx=8, pady=8)
        self.host = ctk.CTkEntry(master=self.clientTab, placeholder_text="e.g. 192.168.1.50")
        self.host.grid(row=0, column=1, padx=12, pady=8)

        self.audioEnabled = ctk.CTkCheckBox(master=self.clientTab, text="Stream audio?", onvalue=1, offvalue=0, command=self.conflictToggle)
        self.audioEnabled.select()
        self.audioEnabled.grid(columnspan=2, row=0, column=2, padx=16, pady=8, sticky="w")

        ctk.CTkLabel(master=self.clientTab, text="Video port:").grid(row=1, column=0, sticky="e", padx=8, pady=8)
        self.vidPort = ctk.CTkEntry(master=self.clientTab)
        self.vidPort.insert(0, "8080")
        self.vidPort.grid(row=1, column=1, padx=12, pady=8)

        self.startMuted = ctk.CTkCheckBox(master=self.clientTab, text="Begin muted?", onvalue=1, offvalue=0)
        self.startMuted.deselect()
        self.startMuted.grid(columnspan=2, row=1, column=2, padx=16, pady=8, sticky="w")

        ctk.CTkLabel(master=self.clientTab, text="Audio port:").grid(row=2, column=0, sticky="e", padx=8, pady=8)
        self.audPort = ctk.CTkEntry(master=self.clientTab)
        self.audPort.insert(0, "8081")
        self.audPort.grid(row=2, column=1, padx=12, pady=8)

        ctk.CTkLabel(master=self.clientTab, text="Starting volume:").grid(row=2, column=2, sticky="e", padx=8, pady=8)
        self.startVolume = ctk.CTkEntry(master=self.clientTab, width=70)
        self.startVolume.insert(0, "50")
        self.startVolume.grid(row=2, column=3, padx=8, pady=8, sticky="w")

        ctk.CTkLabel(master=self.clientTab, text="Bitrate (Mbps):").grid(row=3, column=0, sticky="e", padx=8, pady=8)
        self.startBitrate = ctk.CTkEntry(master=self.clientTab, width=70)
        self.startBitrate.insert(0, "12")
        self.startBitrate.grid(row=3, column=1, padx=12, pady=8, sticky="w")

        self.startBtn = ctk.CTkButton(master=self.clientTab, text="Start 1080p60 Stream", command=self.verify)
        self.startBtn.grid(columnspan=4, row=4, column=0, padx=20, pady=16)

        # streamer options
        self.currVol = IntVar(value=50)
        self.volSlider = ctk.CTkSlider(
            master=self.streamControls, state="disabled", orientation="vertical",
            variable=self.currVol, from_=0, to=100, number_of_steps=100, command=self.updateVol
        )
        self.volLabel = ctk.CTkLabel(master=self.streamControls, text="Vol: 50%")
        self.volSlider.set(50)
        self.volSlider.grid(row=0, column=0, rowspan=2, padx=20, pady=8)
        self.volLabel.grid(row=2, column=0, padx=20)

        ctk.CTkLabel(master=self.streamControls, text="Live Bitrate:").grid(row=0, column=1, sticky="e", padx=10, pady=12)
        self.liveBitrateVar = IntVar(value=12)
        self.liveBitrateSlider = ctk.CTkSlider(
            master=self.streamControls, state="disabled",
            from_=MIN_BITRATE_MBPS, to=MAX_BITRATE_MBPS,
            number_of_steps=(MAX_BITRATE_MBPS - MIN_BITRATE_MBPS),
            variable=self.liveBitrateVar, command=self.onBitrateSlide
        )
        self.liveBitrateSlider.grid(row=0, column=2, padx=10, pady=12, sticky="ew")
        self.liveBitrateLabel = ctk.CTkLabel(master=self.streamControls, text="12 Mbps")
        self.liveBitrateLabel.grid(row=0, column=3, padx=8, pady=12, sticky="w")

        self.muteBtn = ctk.CTkButton(master=self.streamControls, state="disabled", text="Toggle Mute", command=self.toggleMute)
        self.muteBtn.grid(row=1, column=1, padx=10, pady=12)

        self.endBtn = ctk.CTkButton(master=self.streamControls, state="disabled", text="End Stream", command=self.endStream)
        self.endBtn.grid(row=1, column=2, padx=10, pady=12)

    def verify(self):
        safe = True
        if not re.match(r'^(\b25[0-5]|\b2[0-4][0-9]|\b[01]?[0-9][0-9]?)(\.(25[0-5]|2[0-4][0-9]|[01]?[0-9][0-9]?)){3}$', self.host.get().strip()):
            safe = False
        try:
            vport = int(self.vidPort.get())
            if vport < 1 or vport > 65535:
                safe = False
            if self.audioEnabled.get():
                aport = int(self.audPort.get())
                vol = int(self.startVolume.get())
                if aport < 1 or aport > 65535 or aport == vport:
                    safe = False
                vol = max(0, min(100, vol))
                self.startVolume.delete(0, "end")
                self.startVolume.insert(0, str(vol))
            br = int(self.startBitrate.get())
            br = max(MIN_BITRATE_MBPS, min(MAX_BITRATE_MBPS, br))
            self.startBitrate.delete(0, "end")
            self.startBitrate.insert(0, str(br))
        except ValueError:
            safe = False

        if safe:
            self.playerBuilder()

    def toggleMute(self):
        if self.player is not None:
            muted = self.player.toggleMute()
            self.muteBtn.configure(text="Unmute" if muted else "Toggle Mute")

    def updateVol(self, volume):
        v = int(round(volume))
        if self.player is not None:
            self.player.setVolume(v)
        self.volLabel.configure(text=f"Vol: {v}%")

    def onBitrateSlide(self, val):
        mbps = int(round(val))
        self.liveBitrateLabel.configure(text=f"{mbps} Mbps")
        if self._bitrate_after_id is not None:
            self.after_cancel(self._bitrate_after_id)
        self._bitrate_after_id = self.after(250, lambda m=mbps: self._applyLiveBitrate(m))

    def _applyLiveBitrate(self, mbps):
        self._bitrate_after_id = None
        if self.player is not None:
            self.player.setBitrate(mbps)

    def _watchPlayer(self):
        if self.player is None:
            return
        if self.player.isRunning():
            self.after(200, self._watchPlayer)
        else:
            self.endStream()

    def _onClose(self):
        if self.player is not None:
            self.player.quit()
            self.player = None
        self.destroy()

    def endStream(self):
        if self._bitrate_after_id is not None:
            self.after_cancel(self._bitrate_after_id)
            self._bitrate_after_id = None
        if self.player is not None:
            self.player.quit()
            self.player = None

        for w in (self.volSlider, self.muteBtn, self.liveBitrateSlider, self.endBtn):
            w.configure(state="disabled")

        for child in self.clientTab.winfo_children():
            try:
                child.configure(state="normal")
            except Exception:
                pass

        self.conflictToggle()
        self.tabContainer.set("Client Options")

    def conflictToggle(self):
        state = "normal" if self.audioEnabled.get() else "disabled"
        for w in (self.startVolume, self.startMuted, self.audPort):
            w.configure(state=state)

    def playerBuilder(self):
        host = self.host.get().strip()
        vport = int(self.vidPort.get())
        aport = int(self.audPort.get()) if self.audioEnabled.get() else 8081
        vol = int(self.startVolume.get()) if self.audioEnabled.get() else 50
        muted = bool(self.startMuted.get()) if self.audioEnabled.get() else False
        br = int(self.startBitrate.get())

        self.player = H264StreamPlayer(
            host=host,
            port=vport,
            audio=bool(self.audioEnabled.get()),
            audio_port=aport,
            volume=vol,
            muted=muted,
            bitrate_mbps=br,
            verbose=False,
        )

        self.liveBitrateVar.set(br)
        self.liveBitrateSlider.set(br)
        self.liveBitrateLabel.configure(text=f"{br} Mbps")
        self.liveBitrateSlider.configure(state="normal")
        self.endBtn.configure(state="normal")

        if self.audioEnabled.get():
            self.currVol.set(vol)
            self.volSlider.set(vol)
            self.volLabel.configure(text=f"Vol: {vol}%")
            self.volSlider.configure(state="normal")
            self.muteBtn.configure(state="normal", text="Unmute" if muted else "Toggle Mute")

        for child in self.clientTab.winfo_children():
            try:
                child.configure(state="disabled")
            except Exception:
                pass

        self.player.start()
        self.tabContainer.set("Stream Controls")
        self.after(200, self._watchPlayer)

    def setIcon(self):
        try:
            if sys.platform.startswith("win"):
                self.iconbitmap(resourcePath("icon.ico"))
            else:
                self.icon_image = PhotoImage(file=resourcePath("icon.png"))
                self.iconphoto(True, self.icon_image)
        except TclError:
            pass # icon not a core functionality, no reason to care whether user chooses to download it


if __name__ == "__main__":
    app = App()
    app.mainloop()
