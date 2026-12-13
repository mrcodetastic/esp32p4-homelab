# ESP32-P4-NANO Copyparty

> **A pocket-sized, native ESP-IDF file server inspired by [copyparty](https://github.com/9001/copyparty)** — turning a **Waveshare ESP32-P4-NANO** + an **exFAT USB HDD/SSD** into a blazing-fast LAN & Wi-Fi file server with resumable chunked uploads, 64-bit Range media streaming, mDNS, SNTP timestamps, Captive Portal Wi-Fi onboarding, and a password-protected Wi-Fi Admin console.

![ESP32-P4-NANO Copyparty Architecture](docs/images/hero-architecture.jpg)

[![Target: ESP32-P4](https://img.shields.io/badge/Target-ESP32--P4--NANO-f5a623?style=flat-square)](#hardware--pinout)
[![ESP-IDF: v5.5+](https://img.shields.io/badge/ESP--IDF-v5.5%2B-4cc9f0?style=flat-square)](#build--flash)
[![Filesystem: exFAT / FAT32](https://img.shields.io/badge/USB%20Storage-exFAT%20%7C%20FAT32-4ade80?style=flat-square)](#exfat--large-file-support)
[![Wi-Fi: ESP32-C6 esp-hosted](https://img.shields.io/badge/Wi--Fi-ESP32--C6%20SDIO%20esp--hosted-a78bfa?style=flat-square)](#wi-fi-captive-portal--wifi-admin)

---

## Table of Contents

- [Highlights](#highlights)
- [Web UI & User Experience](#web-ui--user-experience)
- [Wi-Fi, Captive Portal & `/wifi-admin`](#wi-fi-captive-portal--wifi-admin)
- [Hardware & Pinout](#hardware--pinout)
- [exFAT & Large File Support](#exfat--large-file-support)
- [Build & Flash](#build--flash)
- [Configuration (`menuconfig`)](#configuration-menuconfig)
- [HTTP & up2k API Reference](#http--up2k-api-reference)
- [Project Structure](#project-structure)
- [Troubleshooting & Tips](#troubleshooting--tips)

---

## Highlights

| Subsystem | What It Does |
| :--- | :--- |
| **USB High-Speed Storage** | Hot-plug USB Mass Storage (HDD / SSD / flash drive) mounted at `/usb0` with **full exFAT & FAT32** support, UTF-8 long filenames, 64-bit file sizes (>4 GB), live capacity bar, and **Safe Eject**. |
| **Copyparty-Style Web UI** | Zero-CDN, 9.3 KB gzip-embedded dark-mode SPA with List & Grid/Gallery views, sortable columns, instant filter, recursive USB HDD search, built-in Image/Video/Audio/Text preview modal, and keyboard shortcuts. |
| **up2k Resumable Uploads** | Drag-and-drop files **and entire folder trees**. Uploads in 512 KB chunks into `.part` files using 64 KB PSRAM buffers; interrupted uploads automatically resume from the exact byte offset and preserve original `mtime`. |
| **64-bit Range Streaming** | Full HTTP `Range` (`206 Partial Content`, `Accept-Ranges: bytes`) with 64-bit FatFs seeks — scrub 4K videos, stream FLAC/MP3 audio, and resume large downloads seamlessly. |
| **100 Mbps Ethernet** | ESP32-P4 internal EMAC + IP101GRI PHY (other PHYs selectable in `menuconfig`) with lwIP 64 KB TCP windows tuned for LAN throughput. |
| **ESP32-C6 Wi-Fi (`esp-hosted`)** | Drives the onboard **ESP32-C6-MINI-1** over 4-bit SDIO. Supports **First-Boot Setup AP**, **Router STA**, **Permanent Standalone AP (with Captive Portal)**, **AP + STA Dual Mode**, or **Ethernet Only**. |
| **Secured `/wifi-admin`** | Dedicated Wi-Fi configuration console protected by an NVS-stored admin password, `HttpOnly; SameSite=Strict` 128-bit session cookies, brute-force lockout, and one-click Wi-Fi network scanning. |
| **mDNS & SNTP** | Zero-config access at `http://copyparty.local` plus automatic NTP clock sync so files written to your exFAT HDD have accurate timestamps. |

---

## Web UI & User Experience

### Live Screenshots (Running on Waveshare ESP32-P4-NANO)

| File Browser & USB Drive Status | Built-in 1080p MP4 Range Streaming Modal |
| :---: | :---: |
| ![Live Copyparty File Browser](docs/images/screenshot-browser.png) | ![Live Video Streaming Preview](docs/images/screenshot-video-preview.jpg) |

The entire frontend lives in [main/web/index.html](main/web/index.html) (pre-compressed into flash as `index.html.gz`, **9.3 KB**) with zero external CDN dependencies — it works 100% offline on an air-gapped LAN or standalone Wi-Fi AP.

### Features at a Glance
- **Drag & Drop Anywhere**: Drop single files, multiple files, or whole nested folders straight onto the browser window.
- **List & Gallery Grid Views**: Switch between high-density file tables and thumbnail Grid view (`▦ Grid`) for photo/media folders.
- **Built-in Media & Text Modal**:
  - **Images**: Full-screen viewer with `←` / `→` gallery navigation.
  - **Video & Audio**: Native HTML5 playback backed by HTTP `206 Partial Content` Range requests for instant seeking.
  - **Text / Code / Logs**: Inline monospace viewer.
- **Deep Search**: Type in the search box to filter the current directory instantly, or press **Enter / 🔍** to run a recursive case-insensitive search across the entire USB HDD.
- **Safe Eject**: Click **⏏ Eject** in the header to cleanly flush and unmount the exFAT filesystem before unplugging your drive.

### Keyboard Shortcuts

| Key | Action |
| :---: | :--- |
| `/` | Focus filter / search input |
| `u` | Open file upload picker |
| `n` | Create new folder |
| `←` / `→` | Previous / next file in Media Preview modal |
| `Esc` | Close modal or blur search box |

### CLI Upload (just like Copyparty!)
Prefer the terminal? Stream files straight to the USB HDD with `curl`:

```bash
curl -T ./archive.tar.gz http://copyparty.local/raw/backups/archive.tar.gz
```

---

## Wi-Fi, Captive Portal & `/wifi-admin`

![Wi-Fi Onboarding and Operating Modes](docs/images/wifi-modes-flow.jpg)

The **Waveshare ESP32-P4-NANO** pairs the ESP32-P4 with an onboard **ESP32-C6-MINI-1** over 4-bit SDIO (`espressif/esp_wifi_remote` + `espressif/esp_hosted`). Ethernet and Wi-Fi coexist seamlessly.

### First-Boot Setup Walkthrough
1. **Power on** your ESP32-P4-NANO (with or without Ethernet plugged in).
2. On first boot (unconfigured NVS), the board broadcasts an open setup Wi-Fi network named **`Copyparty-Setup`** (`192.168.4.1`) with a wildcard UDP/53 **DNS Captive Portal**.
3. Connect from a phone or laptop — the OS captive portal popup will open **`http://192.168.4.1/wifi-admin`** automatically (or open it manually, or visit `http://<ethernet-ip>/wifi-admin`).
4. Sign in with the initial admin password (**`copyparty`** by default).
5. **Change the admin password** in the *Admin Password & Recovery* card, then pick your desired Wi-Fi operating mode:

### Wi-Fi Operating Modes

| Mode | Best For | Behavior |
| :--- | :--- | :--- |
| **Connect to Router (STA)** | Home / office Wi-Fi (no Ethernet cable) | Scans nearby SSIDs, joins your router, advertises `http://copyparty.local`, and syncs SNTP time. If Ethernet has no IP and STA cannot connect within **30 s**, a temporary fallback Setup AP starts automatically so you're never locked out. |
| **Permanent Standalone AP** | Travel, field use, or isolated file sharing | Broadcasts your custom SSID & WPA2 password (or open) at **`192.168.4.1`**. With **Captive Portal DNS** checked, anyone who joins the Wi-Fi is automatically redirected straight to **`http://192.168.4.1/`** (Copyparty)! |
| **Dual Mode (AP + STA)** | Both router access and direct hotspot | Runs STA and Permanent AP simultaneously. |
| **Wi-Fi Off (Ethernet Only)** | Maximum wired-only simplicity | Disables the Wi-Fi radio; Copyparty runs solely over 100 Mbps Ethernet. |

### Securing & Recovering `/wifi-admin`
- **Hidden / Configurable URL**: Defaults to `/wifi-admin` (changeable in `menuconfig` via `CONFIG_COPYPARTY_WIFI_ADMIN_URL`).
- **Session Security**: Constant-time password check against the NVS-stored password, cryptographically random 128-bit `HttpOnly; SameSite=Strict` session cookies (1-hour rolling TTL), and automatic 5-second lockout after 5 failed attempts.
- **Reconfiguring Later**: Visit `http://copyparty.local/wifi-admin` (or `http://192.168.4.1/wifi-admin` in AP mode) at any time.
- **Forgotten Password / Recovery**:
  - Trigger **Factory Reset Wi-Fi** inside `/wifi-admin`, **OR**
  - Configure an optional active-LOW physical button via `CONFIG_COPYPARTY_FACTORY_RESET_GPIO` (hold 5 s to wipe Wi-Fi & admin password back to defaults), **OR**
  - Run `idf.py erase-flash` / erase the `nvs` partition.

---

## Hardware & Pinout

Defaults are pre-configured for the **Waveshare ESP32-P4-NANO** (16 MB Flash, 32 MB 200 MHz PSRAM) and are fully customizable in `menuconfig`.

### Ethernet (Internal EMAC + IP101GRI PHY)

| Signal | ESP32-P4 GPIO | Notes |
| :--- | :---: | :--- |
| **SMI MDC** | `GPIO 31` | Configurable in `menuconfig` |
| **SMI MDIO** | `GPIO 52` | Configurable in `menuconfig` |
| **PHY Reset** | `GPIO 51` | Configurable in `menuconfig` (`-1` to disable) |
| **PHY Address** | `1` | IP101GRI (Generic, RTL8201, LAN87xx, DP83848, KSZ80xx also supported) |
| **RMII Fixed Pins** | `GPIO 28–30, 34–35, 49–50` | *Note: Do not assign `GPIO 35` to a reset button on P4-NANO — it is `TXD1`.* |

### Onboard ESP32-C6-MINI-1 (`esp-hosted` 4-bit SDIO Slot 1)

| Signal | ESP32-P4 GPIO |
| :--- | :---: |
| **SDIO CLK** | `GPIO 18` |
| **SDIO CMD** | `GPIO 19` |
| **SDIO D0 / D1 / D2 / D3** | `GPIO 14 / 15 / 16 / 17` |
| **ESP32-C6 Reset** | `GPIO 54` |

### USB High-Speed Host (USB-A)
> **Important Power Note for Mechanical USB HDDs**: Spinning 2.5" USB hard drives can draw **500–900 mA** during spin-up. Use a strong 5V power supply (e.g. 5V/3A on the board's USB-C power input or PoE module) or a **powered USB hub / Y-cable** so the HDD doesn't brown out during spin-up or heavy writes.

---

## exFAT & Large File Support

Stock ESP-IDF v5.5 disables exFAT in `components/fatfs/src/ffconf.h` (`#define FF_FS_EXFAT 0`).

To keep your global ESP-IDF installation completely untouched, this repo includes a lightweight **project-local FatFs override** in [`components/fatfs/`](components/fatfs/):
- Compiles the upstream ChaN FatFs sources directly from `$ENV{IDF_PATH}/components/fatfs` (no duplicated 2 MB source tree).
- Force-includes our [`components/fatfs/src/ffconf.h`](components/fatfs/src/ffconf.h) with `PUBLIC` visibility so `fatfs`, `usb_host_msc`, and `main` all share the exact same ABI:
  - `FF_FS_EXFAT = 1` (read/write exFAT + FAT32/16/12)
  - `FF_USE_LFN = 3` (heap-allocated UTF-8 long filenames up to 255 chars)
  - `FSIZE_t = uint64_t` (files **> 4 GB** supported natively in directory listings, Range downloads, and up2k chunked uploads!)

---

## Build & Flash

### Prerequisites
- **ESP-IDF v5.5+** (tested with **v5.5.6** on Windows & Linux)
- **Waveshare ESP32-P4-NANO** (**ESP32-P4 silicon rev v1.x** is configured by default via `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y` and `CONFIG_ESP32P4_REV_MIN_100=y`; if you have a rev v3.x board, uncheck `Select ESP32-P4 revisions <3.0` in `idf.py menuconfig` -> *Component config -> Hardware Settings -> Chip revision*)
- Standard `esp-hosted` SDIO slave firmware on the onboard ESP32-C6-MINI-1 (ships pre-flashed from the factory)

### Commands

```powershell
# 1. Activate your ESP-IDF v5.5+ environment, then select target:
idf.py set-target esp32p4

# 2. (Optional) Customize Ethernet PHY, HTTP port, mDNS hostname, TZ, or /wifi-admin defaults:
idf.py menuconfig

# 3. Build the firmware (~1.02 MB binary):
idf.py build

# 4. Flash and open serial monitor (replace COM10 with your port):
idf.py -p COM10 flash monitor
```

### Updating the Embedded Web UI
If you edit [`main/web/index.html`](main/web/index.html) or [`main/web/wifi_admin.html`](main/web/wifi_admin.html), re-compress them before running `idf.py build`:

```powershell
python -c "import gzip; [open(f'main/web/{n}.gz','wb').write(gzip.compress(open(f'main/web/{n}','rb').read(),9)) for n in ('index.html','wifi_admin.html')]"
```

---

## Configuration (`menuconfig`)

Navigate to **`ESP32-P4 Copyparty Configuration`** in `idf.py menuconfig`:

| Kconfig Option | Default | Description |
| :--- | :--- | :--- |
| `COPYPARTY_HTTP_PORT` | `80` | HTTP server TCP port (`80` for `http://copyparty.local`; classic copyparty uses `3923`). |
| `COPYPARTY_MDNS_HOSTNAME` | `copyparty` | mDNS hostname (`http://<hostname>.local`). |
| `COPYPARTY_SNTP_SERVER` | `pool.ntp.org` | NTP server for accurate exFAT file timestamps. |
| `COPYPARTY_TIMEZONE` | `UTC0` | POSIX TZ string (e.g. `EST5EDT,M3.2.0,M11.1.0`, `CET-1CEST,M3.5.0,M10.5.0/3`). |
| `COPYPARTY_ETH_PHY_MODEL` | `IP101` | RMII PHY chip (`IP101`, `Generic`, `RTL8201`, `LAN87xx`, `DP83848`, `KSZ80xx`). |
| `COPYPARTY_ETH_MDC_GPIO` / `MDIO` / `RST` / `ADDR` | `31` / `52` / `51` / `1` | Ethernet SMI & reset GPIOs. |
| `COPYPARTY_USB_VBUS_GPIO` | `-1` | Optional GPIO driven HIGH to enable USB VBUS 5V (`-1` = hardware-powered). |
| `COPYPARTY_WIFI_DEFAULT_AP_SSID` | `Copyparty-Setup` | First-boot / fallback Setup AP SSID. |
| `COPYPARTY_WIFI_ADMIN_URL` | `/wifi-admin` | URL path for the secured Wi-Fi Admin UI. |
| `COPYPARTY_WIFI_ADMIN_DEFAULT_PASS` | `copyparty` | Initial password for `/wifi-admin` before changed in NVS. |
| `COPYPARTY_WIFI_STA_FALLBACK_SEC` | `30` | Seconds before STA-only mode launches a fallback Setup AP if offline (`0` = never). |
| `COPYPARTY_FACTORY_RESET_GPIO` | `-1` | Optional active-LOW GPIO (hold 5 s to reset Wi-Fi & admin password). |

---

## HTTP & up2k API Reference

### Resumable Chunked Upload Flow (`up2k`)

```mermaid
sequenceDiagram
    participant Browser
    participant ESP32P4 as ESP32-P4 HTTP Server
    participant HDD as exFAT USB HDD

    Browser->>ESP32P4: POST /api/upload/init {path, size, mtime}
    ESP32P4->>HDD: Check existing <path>.part size
    ESP32P4-->>Browser: {id, offset, chunk_size: 524288, resumed}
    loop Until offset == size
        Browser->>ESP32P4: PUT /api/upload/chunk?id=...&offset=... (512 KB)
        ESP32P4->>HDD: 64-bit f_lseek + 64 KB PSRAM buffered f_write + f_sync
        ESP32P4-->>Browser: {ok: true, received}
    end
    Browser->>ESP32P4: POST /api/upload/finish?id=...
    ESP32P4->>HDD: f_rename(<path>.part -> <path>) + f_utime(mtime)
    ESP32P4-->>Browser: {ok: true}
```

### Endpoint Summary

| Method & Path | Auth | Purpose |
| :--- | :---: | :--- |
| `GET /` | Public | Serves gzipped Copyparty Web UI (or `302` Captive Portal redirect when active) |
| `GET /api/info` | Public | Board heap/PSRAM, uptime, Ethernet & Wi-Fi IPs, SNTP clock, USB HDD stats |
| `GET /api/ls?path=/...` | Public | Streamed JSON directory listing (64-bit file sizes, Unix mtimes, MIME types) |
| `GET /api/search?q=...&path=/` | Public | Recursive case-insensitive search across USB HDD (up to 200 matches) |
| `GET /dl/<path>[?dl=1]` | Public | 64-bit HTTP Range (`206`) download & media streaming (`?dl=1` forces attachment) |
| `POST /api/mkdir` | Public | Create directory (and parents) |
| `POST /api/rename` | Public | Rename or move file/directory |
| `POST /api/delete` | Public | Delete file or recursively delete directory (supports single `path` or `paths[]`) |
| `POST /api/eject` | Public | Safely unmount USB HDD |
| `POST /api/upload/init` | Public | Start or resume a chunked `.part` upload session |
| `PUT /api/upload/chunk` | Public | Write a chunk at a 64-bit byte offset |
| `POST /api/upload/finish` | Public | Finalize `.part` rename & apply original `mtime` |
| `DELETE /api/upload/cancel` | Public | Abort session & delete `.part` file |
| `PUT /raw/<path>` | Public | Direct raw upload (`curl -T`) |
| `GET /wifi-admin` | Cookie Gate | Serves password-protected Wi-Fi Admin UI |
| `POST /api/wifi/login` / `logout` | Password | Authenticate & issue/clear `HttpOnly` session cookie |
| `GET /api/wifi/config` / `scan` | Admin Cookie | Read Wi-Fi config/status or scan nearby Wi-Fi networks |
| `POST /api/wifi/save` / `password` / `reset` | Admin Cookie | Apply Wi-Fi settings, change admin password, or factory-reset Wi-Fi |

---

## Project Structure

```text
esp32p4-copyparty/
├── CMakeLists.txt
├── partitions.csv                # 16 MB Flash table (4 MB factory app + NVS)
├── sdkconfig.defaults            # ESP32-P4-NANO defaults (PSRAM, exFAT, EMAC, esp-hosted SDIO)
├── docs/images/                  # Architecture, Wi-Fi flow, and Web UI visuals
├── components/
│   └── fatfs/                    # Project-local exFAT + UTF-8 LFN FatFs override
└── main/
    ├── CMakeLists.txt
    ├── Kconfig.projbuild         # Menuconfig options
    ├── idf_component.yml         # usb_host_msc, mdns, esp_wifi_remote, esp_hosted
    ├── main.c                    # App startup (NVS, USB, Ethernet, Wi-Fi, HTTP)
    ├── usb_storage.c / .h        # USB Host MSC auto-mounter, exFAT stats, Safe Eject
    ├── net_manager.c / .h        # ESP32-P4 EMAC Ethernet, mDNS, SNTP clock sync
    ├── wifi_config.c / .h        # NVS persistence for Wi-Fi modes & admin password
    ├── dns_captive.c / .h        # Lightweight UDP/53 wildcard Captive Portal DNS server
    ├── wifi_manager.c / .h       # esp-hosted ESP32-C6 STA/AP/APSTA controller & fallback
    ├── wifi_admin_http.c / .h    # Session-cookie auth & /wifi-admin REST API
    ├── upload_up2k.c / .h        # Resumable 64-bit chunked uploader + raw PUT
    ├── http_server.c / .h        # Copyparty HTTP server, Range streaming, search, captive redirect
    ├── mime_types.c / .h         # MIME table, URL decode, JSON escape, FAT time conversion
    └── web/
        ├── index.html(.gz)       # Embedded Copyparty SPA (9.3 KB gzipped)
        └── wifi_admin.html(.gz)  # Embedded Wi-Fi Admin SPA (4.4 KB gzipped)
```

---

## Troubleshooting & Tips

- **USB HDD doesn't mount or keeps disconnecting**:
  - Check serial monitor logs (`usb_store`). Mechanical HDDs often need an external 5V powered hub or Y-cable.
  - Ensure the drive has a standard **exFAT** or **FAT32** partition (NTFS / ext4 / APFS are not supported by FatFs).
- **`esp_wifi_init` fails on boot**:
  - Copyparty will **still start on Ethernet** gracefully.
  - Verify your onboard ESP32-C6-MINI-1 is running compatible `esp-hosted` SDIO slave firmware (factory default on Waveshare ESP32-P4-NANO) and that `ESP_HOSTED_SDIO_GPIO_RESET_SLAVE=54` matches your board revision.
- **Captive portal doesn't pop up automatically on a phone**:
  - Some OSes cache Wi-Fi portal state — simply open any browser and navigate directly to **`http://192.168.4.1`** (or **`http://192.168.4.1/wifi-admin`**).
- **`copyparty.local` doesn't resolve on Windows/Android**:
  - Use the IP address printed in the serial monitor (or `192.168.4.1` in AP mode); mDNS works natively on macOS, Linux (Avahi), iOS, and Windows 10/11.
