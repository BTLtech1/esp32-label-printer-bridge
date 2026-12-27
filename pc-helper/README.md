# BTL Voice Helper (Windows PC, optional, being tested)

Runs [Whisper](https://github.com/ggml-org/whisper.cpp) (whisper.cpp, MIT licence) on a PC, so labels you speak into an
ear board are turned into text by a much bigger speech model than fits on the board. Everything stays on your home network.

1. Update the bridge (1.35.0 or newer) and the ear board (standard speech model) from their pages.
2. Download this folder to the PC and double-click `Start BTL Voice Helper.cmd`. The first run downloads the Whisper
   program (about 9 MB) and the `small.en` speech model (about 470 MB) into the folder.
3. Type your bridge's name when it asks. If Windows Firewall asks, tick **Private networks** only and click **Allow**.
4. The bridge's Voice page says "Connected" under **Use a PC for better accuracy**. Hold the record key and talk.

Keep the window open while you want to use it. When it's closed or the PC is off, labels use the ear's own words.

- **"No answer from ..." on the Voice page:** set the PC's Wi-Fi to a *Private* network in Windows, and allow
  `whisper-server.exe` under Windows Firewall > Allow an app. With a VPN on, turn on its local network sharing.
- **Another bridge:** delete `bridge.txt` in this folder and start the helper again.
- **Turn it off:** empty the PC address on the Voice page and press Save.
