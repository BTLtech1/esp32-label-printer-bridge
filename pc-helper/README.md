# BTL Voice Helper (Windows PC, optional, being tested)

Turns labels you speak into an ear board into text with a much bigger speech model than fits on the board. Everything
stays on your home network. You choose the model each time it starts (Enter keeps the last one):

| | Model | Download | Notes |
|---|---|---|---|
| 1 | [Cohere Transcribe 2](https://huggingface.co/cstr/cohere-transcribe-2.0-GGUF) (Apache 2.0) | 2.3 GB | most accurate on paper, about 5 GB of memory |
| 2 | [Cohere Transcribe 2 Nano](https://huggingface.co/cstr/cohere-transcribe-2.0-nano-GGUF) (Apache 2.0) | 0.5 GB | smaller and faster |
| 3 | [Whisper small](https://github.com/ggml-org/whisper.cpp) (MIT) | 0.5 GB | |
| 4 | Compare 1 and 3 | both | both hear each recording, Cohere's words print, results are kept in `compare.csv` |

The Cohere models run in [CrispASR](https://github.com/CrispStrobe/CrispASR) and Whisper in whisper.cpp (both MIT).

1. Update the bridge (1.35.0 or newer) and the ear board (standard speech model) from their pages.
2. Download this folder to the PC and double-click `Start BTL Voice Helper.cmd`. Pick a model; the first time, it is
   downloaded into the folder.
3. Type your bridge's name when it asks. If Windows Firewall asks, tick **Private networks** only and click **Allow**.
4. The bridge's Voice page says "Connected" under **Use a PC for better accuracy**. Hold the record key and talk.

Keep the window open while you want to use it. When it's closed or the PC is off, labels use the ear's own words.

- **Names it gets wrong:** put them in `words.txt`, one per line, and start the helper again. The model then expects them.
- **"No answer from ..." on the Voice page:** set the PC's Wi-Fi to a *Private* network in Windows, and allow
  Windows PowerShell under Windows Firewall > Allow an app. With a VPN on, turn on its local network sharing.
- **Another bridge:** delete `bridge.txt` in this folder and start the helper again.
- **Turn it off:** empty the PC address on the Voice page and press Save.
