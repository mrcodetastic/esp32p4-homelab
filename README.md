# ESP32-P4 Homelab (Copyparty + Jellyfin + AdBlocker)

> **Why does this exist?**
> Because AI data centers have driven RAM and electricity prices through the roof, second-hand Dell USFF / OptiPlex TinyMiniMicro PCs aren't cheap anymore, and Raspberry Pis have turned into an overpriced corporate sell-out. So now we're forced to squeeze every last drop of value out of a cheap, ~1 W **Waveshare ESP32-P4-NANO** — turning a microcontroller into an entire **exFAT USB NAS, Jellyfin Direct Play media server, network-wide DNS AdBlocker, and Wi-Fi AP**.

![ESP32-P4-NANO Homelab Architecture](docs/images/hero-architecture.jpg)

[![Target: ESP32-P4](https://img.shields.io/badge/Target-ESP32--P4--NANO-f5a623?style=flat-square)](#hardware--pinout)
[![ESP-IDF: v5.5+](https://img.shields.io/badge/ESP--IDF-v5.5%2B-4cc9f0?style=flat-square)](#build--flash)
[![Filesystem: exFAT / FAT32](https://img.shields.io/badge/USB%20Storage-exFAT%20%7C%20FAT32-4ade80?style=flat-square)](#exfat--large-file-support)
[![Jellyfin: Direct Play](https://img.shields.io/badge/Jellyfin-Roku%20Direct%20Play%20%3A8096-a78bfa?style=flat-square)](#jellyfin-media-server-8096--udp-7359)
[![AdBlocker: DNS Sinkhole](https://img.shields.io/badge/AdBlocker-UDP%20%3A53%20%2F%20%2Fadblock-f87171?style=flat-square)](#adblocker-dns-sinkhole-udp-53--adblock)

---

## Table of Contents

- [Highlights](#highlights)
- [Copyparty Web UI & File Server (`:80`)](#copyparty-web-ui--file-server-80)
- [Jellyfin Media Server (`:8096` + UDP `7359`)](#jellyfin-media-server-8096--udp-7359)
- [AdBlocker DNS Sinkhole (`UDP :53` + `/adblock`)](#adblocker-dns-sinkhole-udp-53--adblock)
- [Wi-Fi, Captive Portal & `/wifi-admin`](#wi-fi-captive-portal--wifi-admin)
- [Hardware & Pinout](#hardware--pinout)
- [exFAT & Large File Support](#exfat--large-file-support)
- [Build & Flash](#build--flash)
- [Configuration (`menuconfig`)](#configuration-menuconfig)
- [Project Structure](#project-structure)
- [Troubleshooting & Tips](#troubleshooting--tips)

---

## Highlights

| Subsystem | What It Does |
| :--- | :--- |
| **USB High-Speed Storage** | Hot-plug USB Mass Storage (HDD / SSD / flash drive) mounted at `/usb0` with **full exFAT & FAT32** support, GPT & MBR, UTF-8 long filenames, 64-bit file sizes (>4 GB), live capacity bar, and **Safe Eject**. |
| **Copyparty-Style Web UI (`:80`)** | Zero-CDN, 9.4 KB gzip-embedded dark-mode SPA with List & Grid/Gallery views, sortable columns, recursive search, Image/Video/Audio/Text preview modal, **up2k resumable chunked uploads**, and 64-bit HTTP Range streaming. |
| **Jellyfin Direct Play (`:8096`)** | Minimal Jellyfin-compatible Direct Play REST API + **UDP `7359` auto-discovery** targeted at **Roku** clients (no `jellyfin-web` UI). Lightweight MP4/MKV header probing, sidecar `.srt`/`.vtt` subtitles, resume tracking, and background **TMDB / TVMaze** poster scraping. |
| **AdBlocker DNS (`UDP :53`)** | Native ESP-IDF refactor of `ESP32_AdBlocker` v5.x unified with the Captive Portal: **262,144-slot PSRAM hash table** (~180k domains), subdomain blocking, 512-entry response cache, USB snapshot restore, and **`/adblock`** dashboard. |
| **100 Mbps Ethernet + ESP32-C6 Wi-Fi** | Internal EMAC + IP101GRI Ethernet coexisting with onboard **ESP32-C6-MINI-1** (`esp-hosted` 4-bit SDIO): First-Boot Setup AP, Router STA, Permanent Standalone AP (with Captive Portal), or Ethernet-only, secured at **`/wifi-admin`**. |
| **mDNS & SNTP** | Zero-config access at `http://copyparty.local` plus automatic NTP clock sync for accurate exFAT timestamps. |

---

## Copyparty Web UI & File Server (`:80`)

### Live Screenshots (Running on Waveshare ESP32-P4-NANO)

| File Browser & USB Drive Status | Built-in 1080p MP4 Range Streaming Modal |
| :---: | :---: |
| ![Live Copyparty File Browser](docs/images/screenshot-browser.png) | ![Live Video Streaming Preview](docs/images/screenshot-video-preview.jpg) |

- **Drag & Drop Anywhere**: Drop single files, multiple files, or whole nested folders straight onto the browser window — uploads run in 512 KB `.part` chunks using 64 KB PSRAM buffers and automatically resume on disconnect.
- **Built-in Media & Text Modal**: Full-screen image gallery (`←`/`→`), HTML5 video/audio playback via HTTP `206 Partial Content` Range requests, and inline text/code viewer.
- **CLI Upload (`curl -T`)**:
  ```bash
  curl -T ./movie.mp4 http://copyparty.local/raw/media/movies/movie.mp4
  ```
- **WebDAV Network Drive (`/dav`)**:
  Mount the ESP32-P4's storage directly as a native network drive on Windows, macOS, or Linux:
  - **Windows**: `net use Z: http://copyparty.local/dav` (or Map Network Drive -> `http://copyparty.local/dav`)
  - **macOS**: Finder -> *Go -> Connect to Server* -> `http://copyparty.local/dav`
  - **Linux**: `gio mount dav://copyparty.local/dav` (or `davfs2`)
- **Shortcuts**: `/` (search), `u` (upload), `n` (new folder), `←`/`→` (gallery), `Esc` (close).

### Multi-Volume Storage & `/config` Priority
The firmware supports **1 MicroSD card (`/sd`) + up to 4 simultaneous USB MSC drives (`/usb0`..`/usb3`)** via a USB hub (`CONFIG_FATFS_VOLUME_COUNT=6`).

- **Virtual Root & Volume Addressing**:
  - When multiple drives are mounted, the root `/` lists `/sd` and `/usb0`..`/usb3` (and/or configured shares).
  - Paths in `jellyfin.json` and `copyparty.json` can target a specific drive by mount prefix (`/sd/media/movies`, `/usb0/media/tv`) or by **volume label** (`@MOVIES/media/movies`).
- **Mandatory `/media` & Per-Drive `/cache`**:
  - Every mounted drive automatically gets a `/media` directory.
  - Any drive referenced by a Jellyfin library automatically gets `/cache/images` on **that same drive** for posters and backdrops.
- **Deterministic `/config` Priority**:
  1. `/sd/config` if a MicroSD card is mounted.
  2. Otherwise, the first mounted USB drive (`usb0`..`usb3`) that already contains a `/config` directory.
  3. Otherwise, `/config` is auto-created on `/sd` (if present) or `/usb0`.

### Optional Copyparty ACLs (`/config/copyparty.json`)
By default (when `/config/copyparty.json` does not exist), all mounted drives are open read-write (`rw`) with no password. On first boot, `/config/copyparty.example.json` is auto-created as a template—rename or copy it to `/config/copyparty.json` to enable users and per-share permissions across both the **Web UI** (via the Login pill / session cookie) and **WebDAV** (`/dav`, via HTTP Basic Auth):

```json
{
  "users": {
    "admin": "secret123",
    "guest": ""
  },
  "shares": [
    { "name": "media",  "path": "/usb0/media", "r": ["*"], "rw": ["admin"] },
    { "name": "sd",     "path": "/sd",         "rw": ["admin"] }
  ]
}
```

---

## Jellyfin Media Server (`:8096` + UDP `7359`)

Upload movies and TV shows via Copyparty (`:80`), click **`🎬 ↻`** in the toolbar, and stream them via Direct Play on the **Jellyfin Roku** channel.

> **Client Scope & Limitations**
> - **Roku MVP Only (No Web UI):** This firmware implements only the minimal Jellyfin REST API endpoints required for **Roku** Direct Play. No `jellyfin-web` frontend is bundled — visiting `http://<ip>:8096/` in a browser (or hitting unimplemented routes) intentionally returns `404 Not implemented`.
> - **Official Jellyfin Android Mobile App Not Supported:** Because the official Jellyfin Android phone app is a WebView wrapper that loads `/web/index.html` from the server, it cannot render a UI against this device. For browser playback on phones/PCs, use the built-in **Copyparty Web UI (`:80`)**.
> - **Plain HTTP Only:** Port `8096` serves plain HTTP (no TLS/HTTPS). Use UDP `7359` auto-discovery on Roku or enter `http://<esp32-ip>:8096` explicitly.

### Drive Directory Layout
```text
Drive Root (/sd or /usb0../usb3)
├── media/
│   ├── movies/                # Movies (e.g. Big.Buck.Bunny.2008.1080p.mp4 + optional poster.jpg/.srt)
│   └── tv/                    # TV Shows (e.g. Show Name/Season 01/Show.S01E01.mp4)
├── config/                    # Active on the highest-priority config drive (see above)
│   ├── copyparty.example.json # Optional ACL template (rename to copyparty.json to enable)
│   ├── jellyfin.json          # Auto-created on first mount; editable via Copyparty
│   └── adblock.json           # AdBlocker settings & custom block/allow lists
└── cache/                     # Per-drive cache for Jellyfin thumbnails + AdBlocker snapshot
    ├── userdata.json          # Watched status & resume position (ticks)
    ├── adblock_hashes.bin     # Compiled DNS blocklist snapshot (<1s boot restore)
    └── images/                # Cached TMDB / TVMaze posters & backdrops
```

### Example `/config/jellyfin.json`
```json
{
  "server_name": "ESP32-P4 Jellyfin",
  "port": 8096,
  "tmdb_api_key": "",
  "scrape_online": true,
  "users": [
    { "name": "family", "password": "" }
  ],
  "libraries": [
    { "name": "Movies",      "path": "/media/movies", "type": "movies" },
    { "name": "TV Shows",    "path": "/media/tv",     "type": "tvshows" },
    { "name": "Home Videos", "path": "/media/home",   "type": "homevideos" }
  ]
}
```
- **Direct Play Only (No Transcoding)**: A lightweight MP4 (`moov`) & MKV (`EBML`) header prober extracts real codecs, resolution, and duration so Roku Direct Plays without requesting transcoding. (For Roku, use `MP4`/`MKV` with `H.264`/`HEVC` + `AAC`/`AC3`/`EAC3`.)
- **Smart Posters & Metadata**: Checks local `poster.jpg`/`folder.jpg`/`fanart.jpg` first; if online, a background task fetches pre-resized `w342`/`w780` artwork from **TMDB** (when `tmdb_api_key` is set) or keyless **TVMaze** for TV shows into `/cache/images/`.

---

## AdBlocker DNS Sinkhole (`UDP :53` + `/adblock`)

A native ESP-IDF port of [ESP32_AdBlocker](https://github.com/mrcodetastic/ESP32_AdBlocker) running alongside Copyparty and Jellyfin:

- **Unified UDP/53 Engine**: Shares port 53 cleanly with the Wi-Fi Captive Portal (SoftAP setup clients get captive redirect; LAN clients get ad-blocking DNS).
- **PSRAM Hash Table & Subdomain Blocking**: `262,144`-slot hash table in PSRAM (~180,000 domains) with O(1) exact + parent-domain matching, `@@||` exceptions, and hosts / Adblock (`||domain^`) / plain / `*.domain` list parsing.
- **Pass-Through Forwarding & Cache**: 24 concurrent non-blocking upstream queries (`dns1` -> `dns2` failover) + 512-entry PSRAM response cache.
- **Web Dashboard (`/adblock`)**: Visit **`http://copyparty.local/adblock`** (or click **`🛡️ AdBlock`** in Copyparty) to view live stats, pause for 5m/30m, check domains, manage custom allow/block lists, edit up to 3 blocklist URLs, and inspect the last 100 DNS queries with 1-click Block/Allow buttons.
- **Usage**: Point your router's DHCP DNS (or individual device DNS) to the ESP32-P4's IP address.

---

## Wi-Fi, Captive Portal & `/wifi-admin`

![Wi-Fi Onboarding and Operating Modes](docs/images/wifi-modes-flow.jpg)

1. **First Boot**: Broadcasts `Copyparty-Setup` (`192.168.4.1`) with a Captive Portal directing you to **`/wifi-admin`**.
2. **Unlock**: Initial admin password is **`copyparty`** (protected by `HttpOnly` session cookies and 5-attempt lockout — change it immediately!).
3. **Choose Mode**: **Router (STA)** (with 30 s fallback Setup AP if offline), **Permanent Standalone AP** (with optional Captive Portal straight to Copyparty at `192.168.4.1`), **Dual AP + STA**, or **Ethernet Only**.

---

## Hardware & Pinout

Pre-configured for the **Waveshare ESP32-P4-NANO** (16 MB Flash, 32 MB 200 MHz PSRAM):

| Interface | Signals & ESP32-P4 GPIOs |
| :--- | :--- |
| **Ethernet (IP101GRI)** | `MDC=31`, `MDIO=52`, `RST=51`, `Addr=1` (RMII: `28–30, 34–35, 49–50`) |
| **ESP32-C6 (`esp-hosted` SDIO)** | `CLK=18`, `CMD=19`, `D0–D3=14–17`, `Reset=54` (4-bit Slot 1 @ 40 MHz) |
| **MicroSD Card (SDMMC Slot 0)** | `CLK=43`, `CMD=44`, `D0–D3=39–42`, On-chip **LDO ch 4** (works alone or alongside USB as `/sd`) |
| **USB High-Speed Host** | Native USB-A OTG port with **USB 2.0 Hub support** (up to **4 simultaneous USB drives** exposed at `/`, `/usb2`, `/usb3`, `/usb4` alongside `/sd`; use a **powered USB hub** for multiple spinning 2.5" HDDs) |

---

## exFAT & Large File Support

Includes a project-local [`components/fatfs/`](components/fatfs/) override enabling `FF_FS_EXFAT=1`, `FF_LBA64=1` (GPT + MBR), `FF_USE_LFN=3` (UTF-8), and 64-bit `FSIZE_t` (>4 GB files) without modifying your global ESP-IDF installation.

---

## Build & Flash

### Prerequisites
- **ESP-IDF v5.5+** (tested with **v5.5.6**)
- **Waveshare ESP32-P4-NANO** (**ESP32-P4 rev v1.x silicon** is enabled by default via `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y` and `CONFIG_ESP32P4_REV_MIN_100=y`; for rev v3.x boards, uncheck this in `idf.py menuconfig`)

```powershell
idf.py set-target esp32p4
idf.py menuconfig   # Optional: customize pins, ports, mDNS, TZ, Jellyfin, or AdBlocker
idf.py build
idf.py -p COM10 flash monitor
```

---

## Configuration (`menuconfig`)

Under **`ESP32-P4 Copyparty Configuration`**:
- **Server & Discovery**: `COPYPARTY_HTTP_PORT` (`80`), `COPYPARTY_MDNS_HOSTNAME` (`copyparty`), `COPYPARTY_SNTP_SERVER`, `COPYPARTY_TIMEZONE`
- **Ethernet & USB**: `COPYPARTY_ETH_PHY_MODEL` (`IP101`), `MDC`/`MDIO`/`RST`/`ADDR`, `COPYPARTY_USB_VBUS_GPIO`
- **Wi-Fi & Captive Portal**: `COPYPARTY_WIFI_DEFAULT_AP_SSID`, `COPYPARTY_WIFI_ADMIN_URL` (`/wifi-admin`), `COPYPARTY_WIFI_ADMIN_DEFAULT_PASS` (`copyparty`), `COPYPARTY_WIFI_STA_FALLBACK_SEC` (`30`), `COPYPARTY_FACTORY_RESET_GPIO`
- **Jellyfin Media Server**: `COPYPARTY_JELLYFIN_ENABLE` (`y`), `COPYPARTY_JELLYFIN_PORT` (`8096`), `COPYPARTY_JELLYFIN_SERVER_NAME`
- **AdBlocker DNS Sinkhole**: `COPYPARTY_ADBLOCK_ENABLE` (`y`), `COPYPARTY_ADBLOCK_URL` (`/adblock`), `COPYPARTY_ADBLOCK_DNS1` (`1.1.1.1`), `COPYPARTY_ADBLOCK_DNS2` (`8.8.8.8`)

---

## Project Structure

```text
esp32p4-homelab/
├── CMakeLists.txt / partitions.csv / sdkconfig.defaults
├── components/fatfs/             # Project-local exFAT + LBA64 + UTF-8 LFN override
├── docs/images/                  # Architecture, Wi-Fi flow, & live screenshots
└── main/
    ├── main.c                    # Startup orchestration
    ├── usb_storage.c / .h        # Multi-volume SD (/sd) + USB hub (/usb0../usb3), /config priority
    ├── net_manager.c / .h        # Ethernet EMAC, mDNS, SNTP
    ├── wifi_config.c / wifi_manager.c / wifi_admin_http.c / dns_captive.c
    ├── http_server.c / upload_up2k.c / webdav.c / cp_config.c / .h / mime_types.c
    ├── jf_config.c / jf_probe.c / jf_catalog.c / jf_scraper.c / jf_discovery.c / jf_server.c
    ├── adblock_store.c / adblock_dns.c / adblock_http.c
    └── web/                      # Embedded gzipped SPAs (index.html, wifi_admin.html, adblock.html)
```

---

## Troubleshooting & Tips

- **USB HDD doesn't mount**: Mechanical 2.5" drives need 500–900 mA on spin-up — use a powered USB hub or 5V/3A supply, and ensure the drive is formatted as **exFAT** or **FAT32**.
- **ESP32-C6 `Co-proc [0.0.0]` warning**: Your C6 has older factory `esp-hosted` firmware; use `managed_components/espressif__esp_hosted/examples/host_performs_slave_ota` to update it over SDIO in ~15 seconds.
- **Roku won't Direct Play a file**: Ensure the video is `H.264` or `HEVC` inside `.mp4`/`.mkv` with `AAC`/`AC3`/`EAC3` audio (Roku does not Direct Play DTS).
- **`Not implemented` on `http://<ip>:8096` or `parser error = 16` on serial**: Port `8096` is a headless, plain-HTTP Jellyfin Direct Play API for Roku (no `jellyfin-web` UI). `Not implemented` on `/` is expected, and `httpd_parse ... parser error = 16` (`HPE_INVALID_METHOD`) occurs if a client tries HTTPS/TLS against port `8096` — make sure to connect with `http://`.
