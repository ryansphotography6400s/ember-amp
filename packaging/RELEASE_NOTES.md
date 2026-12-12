## Download

| Your computer | Download |
|---|---|
| **Mac** (Apple Silicon or Intel, macOS 11+) | `Ember-Amp-…-Mac.dmg` |
| **Windows** (64-bit Windows 10/11) | `Ember-Amp-…-Windows-Setup.exe` |
| Windows, no installer | `Ember-Amp-…-Windows-Portable.zip` |

No account or sign-in needed. Just download and install.

## New in 1.4.20
- **One mic or two on every cab.** Every cab is now a 4x12 (the smaller ones keep their exact sound as 4x12 Open-Back Airy, Open-Back Wide and Closed Tight). Switch on Mic 2 to put a second mic on any speaker, with its own mic type, position, distance, level and phase flip.
- **Room mic.** A Room knob under the cab adds the sound of the room around it, on every cab.
- **A new Cab page.** Mic 1 on the left, Mic 2 on the right, the cab in the middle with realistic mics you can grab and drag across the speakers.
- **Your presets sound exactly the same.** Mic 2 and the room start off.

## New in 1.4.19
- **A new look, built like real gear.** Every amp is now a black tolex head with a metal mesh grille, glowing valves behind it and a brushed faceplate: silver on Clean, gold on Crunch, black on Distortion, champagne on Solo. The knobs have a printed 0-10 scale.
- **Pedals look like real stompboxes.** Painted metal boxes on a pedalboard, joined by patch cables, with big silver knobs, a red LED and a footswitch that responds the moment you click it.
- **The EQ is now rack hardware.** The curve shows on a glass screen in a metal frame, and the EQ unit wears the faceplate of the amp you're playing, with a lever power switch and a pilot lamp.
- **Everything works as before.** Your presets, settings and every control are unchanged.

## New in 1.4.17
- **ASIO on Windows.** If your audio interface has its own ASIO driver (Focusrite, Audient, MOTU, Steinberg and the like), Ember Amp switches to it on launch and picks a small buffer, for around 5 ms of delay. Switch modes in Audio Settings any time and Ember Amp keeps your choice.

## New in 1.4.16
- **Crunch has real grit now.** The Crunch amp breaks up like a cranked British stack: more mid bark, tighter lows and more power-amp grind. Your presets keep their old volume.
- **Leads sound smoother.** The Solo amp keeps its singing sustain with less fizz and bite up top, and every lead preset got a touch less treble.
- **The gate removes hiss between and after notes.** It now cuts the noise the amp itself adds, so hiss and hum vanish when you stop playing.
- **Chords fade out naturally.** The gate turns down smoothly as a chord dies away instead of chopping it, and your delay and reverb tails still ring out.
- **Every gated amp (Crunch, Distortion and Solo) uses a lighter gate at -71 dB,** so soft notes and long sustains come through untouched.
- **Gate is off by default on Clean.** Clean tones barely make noise, so the gate starts off there. Switch it on by hand if you want it.
- **Much lower delay on Windows.** The app now switches Windows to its low-latency audio mode on first launch and picks the smallest buffer, so your playing feels immediate. If you pick another mode in Audio Settings, the app keeps it.

## New in 1.4.11
- **Stereo / Mono** works on its own: Stereo gives the amp a natural width (mono-safe), Mono keeps it centred. The doubler is optional on top.
- **Mic placement** makes a much bigger difference: the centre of the cone is brighter with more bite, the edge darker and warmer; close up adds bass, far back is thinner and roomier; each speaker sounds more distinct. Presets are re-matched in volume.

## New in 1.4.7
- **EQ:** one ON/OFF switch for the whole EQ. Every band and both cuts can go anywhere from 20 Hz to 20 kHz, with up to +-18 dB.
- **Low and high cut:** drag the LC / HC handles in from the ends of the graph to switch them on (steep 24 dB/octave); drag back to the end or double-click to switch them off.

## New in 1.4
- **CAB page:** a big view of the cabinet. Drag the mic anywhere on any speaker, scroll to move it closer or further (sideways scroll slides it across the cab), pick from 6 cabinets and 4 microphones.
- **EQ page:** a 4-band semi-parametric post EQ with low and high cut, shown as a rack unit plus a curve you can drag.
- **Doubler** (with Spread) and a **Stereo / Mono** switch in the top bar. Ember starts in Mono.
- The app opens with the input muted: click INPUT MUTED when you are ready to play.
- New top bar with icon tabs and preset buttons (save, delete, import, browse), and redesigned pedals.

## New in 1.3
- **Cabs and mics:** every amp can use any of 6 cabinets and 4 microphones, with mic **Position** (centre of the speaker to the edge) and **Distance** (close to 30 cm). Each of the 20 presets has its own setup, and volumes are re-matched.
- **New look:** sculpted amps with a glowing core and engraved circuit lines, on a night-sky background.
- **Fixed:** random crashes when opening the app (an audio-driver bug in the JUCE library when input and output are different devices, and a rare Delay overrun).

## New in 1.2
- New look: realistic black-tolex amps with brushed metal control plates, machined knobs and a cleaner pedalboard.
- Crunch and Solo now have a **Drive** knob too: 20% on every Crunch preset, 55% on every Solo preset (like Distortion), with volumes rebalanced.

## New in 1.1.5
- Ember Amp starts fresh every time you open it. To keep a sound, use **SAVE AS...** to make your own preset. Your audio interface and Stream settings are still remembered.
- Transpose starts at -1 semitone.

## New in 1.1.4
- Ember Amp now has a normal Mac / Windows window: the red close button (or Cmd+Q / Alt+F4) quits, and Audio Settings is under **SETTINGS** at the bottom right (and in the Mac menu bar).

## New in 1.1.3
- Stream: pick any mic on your computer, and your guitar and voice both go to Discord.
- Transpose stays on (or off) when you switch presets.

## Stream to Discord
Play through Discord, OBS or Zoom without screen sharing. Turn on **STREAM** at the bottom of Ember Amp and it sends your amp sound (plus your mic, if you want) to a free virtual cable. Your own monitoring stays exactly as it was.
1. Install the free cable: **BlackHole 2ch** (Mac, existential.audio/blackhole) or **VB-Audio Virtual Cable** (Windows, vb-audio.com/Cable).
2. In Ember Amp, click **STREAM**, then **…** and pick your mic (built-in, headset, USB or an interface input). Discord then gets your guitar and your voice together through the one cable.
3. In Discord, open **Voice & Video**, set Input Device to the cable, and turn **off** Noise Suppression, Echo Cancellation and Automatic Gain Control.

## What you get
- **Ember Amp app**: plug your guitar into your audio interface and play
- **VST3 plugin**: Ableton, Reaper, Cubase, FL Studio, Studio One…
- **AU plugin** (Mac): Logic, GarageBand

4 amps (Clean, Crunch, Distortion, Solo) with 5 presets each, 8 pedals (gate, compressor, overdrive, distortion, pitch, chorus, delay, reverb), a tuner, IR loading and your own saved presets.

## First time opening it
Ember Amp isn't registered with Apple or Microsoft, so your computer asks once:
- **Mac:** if the installer won't open, go to **System Settings → Privacy & Security** and click **Open Anyway**.
- **Windows:** if you see "Windows protected your PC", click **More info → Run anyway**.

Then open **SETTINGS → Audio Settings** (bottom right) in Ember Amp and pick your audio interface.
