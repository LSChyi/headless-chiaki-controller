# Headless Chiaki PS5 Controller Bridge

A lightweight, headless PS5 Remote Play client built on [`chiaki-ng`](https://github.com/streetpea/chiaki-ng) (`libchiaki`) and SDL2, designed to run on a **Raspberry Pi 4 (64-bit / `linux/arm64`)** via **Docker Compose**.

It disables/discards all video and audio decoding (`360p` / `30fps` / lowest bitrate profile with `CHIAKI_AUDIO_VIDEO_DISABLED`) so that any third-party USB or Bluetooth controller connected to the Raspberry Pi can act as a **second controller** on your PS5.

## How Second-Controller Mode Works on PS5

When Remote Play connects to a PS5, it signs in as the PSN account that was registered:
- Keep **Player 1** on your primary DualSense controller signed into your main PSN account.
- Run `chiaki-auth` with a **secondary PSN account** (that also has a user profile on your PS5).
- When `chiaki-controller` connects, the secondary account joins as **Player 2**!

## Project Binaries

1. **`chiaki-auth`**: Interactive setup CLI that:
   - Walks through Sony PSN OAuth login to fetch your `psn_account_id`
   - Discovers your PS5 on the LAN
   - Registers with your PS5's 8-digit Remote Play PIN
   - Saves credentials to `/data/config.json`
2. **`chiaki-controller`**: Headless daemon that:
   - Polls the LAN for your PS5 and connects automatically when the PS5 is awake (does **not** wake it from Rest Mode on startup)
   - Automatically reconnects if the session drops
   - Reads any third-party controller via SDL2 (`SDL_GameController` + hotplugging)
   - Forwards PS5 rumble events back to the controller
   - Maps `Back + Start` (simultaneously) to **Touchpad Click**, `Guide/Home` to **PS Button**, `Back` to **Create/Share**, `Start` to **Options**

## Quick Start (Raspberry Pi 4 / 64-bit)

### 1. Build the Docker image

```bash
docker compose build
```

### 2. Run one-time credential & PS5 registration

Turn on your PS5 and sign into the secondary PSN profile you want to use as Player 2, then run:

```bash
docker compose run --rm chiaki-auth
```

Follow the prompts:
1. Open the printed Sony login URL in a browser, sign in with your **secondary** PSN account, and paste the final `redirect` URL.
2. On your PS5, go to **Settings -> System -> Remote Play -> Link Device** and enter the 8-digit PIN.
3. Credentials are saved to `./data/config.json`.

### 3. Start the headless controller service

```bash
docker compose up -d
```

View logs:

```bash
docker compose logs -f chiaki-controller
```

### Optional: Custom Controller Mappings

If you have an exotic controller not in SDL2's built-in database, place a `gamecontrollerdb.txt` file in `./data/gamecontrollerdb.txt` and restart the container.
