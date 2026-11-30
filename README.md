---
description: "Build the Sugarat device launcher used by desktop multiple-application installation."
kind: "reference"
---

# Sugarat launcher

English | [中文](README.zh.md)

See [contribution instructions](CONTRIBUTING.md) for branches, firmware checks, and pull requests.

The Sugarat launcher displays installed community plays on the SDGOODS ESP32-S3 round badge and opens one independent firmware at a time. Applications return by selecting the factory launcher and restarting. It uses a 10 MiB application pool with sixteen dynamically sized OTA slots; each slot reserves 56 KiB for its icon and publication metadata. Screen, touch, wireless, exit and power behavior require physical acceptance.

Touch and hold a centered app icon to see its details. **Open** or **Update** appears above **Remove**. Tap **Remove**, then **Confirm remove** to uninstall the app. Tap outside the buttons to cancel the confirmation.

On the clock screen, a short press of the power key turns off the screen. Another press within 30 seconds by default restores the clock immediately. The badge keeps running with rendering paused during this interval and then enters deep sleep to save battery. After deep sleep, the next press starts the launcher again. Release the wake press before using the power key for another action.

With the display on, hold the power key for about two seconds to shut down. The display turns off while you are still holding the key. Releasing a hold early cancels shutdown.

## Download applications

Connect the device to Wi-Fi, open **Download applications**, and enter the complete six-digit download code from a community play's detail page, including leading zeroes. The launcher reads `GET /api/v1/community/download-codes/{code}`, displays the published application for confirmation, and requests a ticket with a bodyless `POST /api/v1/community/download-codes/{code}/downloads` and `Idempotency-Key`. The ticket filename, size and SHA-256 must match the confirmed publication before any application slot changes. Firmware bytes retain the installer's image and SHA-256 checks. Missing codes and changed downloads stop installation; check the code or query the publication again. **Check for updates** locates the installed play by its internal ID and obtains its current download code; users do not enter that ID.

## Set up Wi-Fi

On first setup or after choosing **Settings → Change Wi-Fi**, join the Sugarat hotspot shown on the badge. If the setup page does not open automatically, visit `http://192.168.4.1/` in the phone browser. Choose the Wi-Fi network and enter its password. The launcher confirms the connection after it obtains an IP address and saves the credentials, and waits for reconnection if the link drops during confirmation.

On the badge, choose a network and enter its password. Selecting a network opens an empty password field, including for the saved network; editing after a failed attempt retains only the password entered in that setup. Submission matches the selected SSID and security mode against the latest scan results, so a background refresh can change the list order without changing the selected network.

From the clock, **Touch for apps** opens the honeycomb while Wi-Fi is offline or reconnecting. You can open installed apps or change Wi-Fi from Settings. The community catalog refreshes when Wi-Fi returns.

A Wi-Fi join that times out shares the same retry limit as a dropped connection. The launcher keeps showing the connection in progress until it succeeds or uses up the retries.

## Build

Activate ESP-IDF 5.5.4 and run from the repository root:

```sh
idf.py -D IDF_TARGET=esp32s3 build
```

The build produces the launcher app at `build/SDGOODS_LAUNCHER.bin` without opening a serial port. The committed partition table supplies build size limits; the desktop installer generates the live sixteen-slot table. Do not use the build partition table for a multi-application install.

Run `python tests/check_host.py --sdk /absolute/path/to/esp-idf` from this directory with a native C compiler to check catalog paging, cover cache identity and format, download-code lookup, and interrupted transfers. The host checks use cJSON from the supplied SDK and scripted HTTP responses. Their expected output is in `tests/expected/community-flow.txt`. They do not establish device Wi-Fi, display or Flash behavior.

Run `python3 tests/check_wifi.py` from this directory to check on-device network selection across refreshed scans, changed security modes, and queued connection outcomes with a scripted radio. This host check does not establish physical Wi-Fi behavior.

## Honeycomb cache

Community maintainers can use [the image publishing script](tools/publish_community_images.py) with Python 3 and Pillow. Run its `prepare`, `upload`, and `publish` stages in order with the same private directory. The script copies covers to S3 and publishes 112×112 baseline JPEGs in `extra_info.thumbnail_url` with their `extra_info.thumbnail_sha256` digests. Use `--help` for authentication and product selection.

The launcher requests products for the configured hardware, filters compatible plays, and publishes the first usable page on a cold cache before completing the catalog. A download-code result does not wait for its cover. The HTTPS client can reuse a connection for consecutive covers on the same origin.

The first uncached catalog request opens a thumbnail CDN connection in parallel. Covers can reuse that connection if it is ready when the catalog finishes. Catalog and demand-loaded cover requests suspend Wi-Fi modem sleep during the transfer. On opening the honeycomb, the idle return timer waits for the opening icons to finish loading, the Wi-Fi link to drop, or a 15-second limit.

The initial catalog request and opening-ring icons take priority over automatic launcher version checks. Opening the honeycomb or entering a download code interrupts a running check; the launcher checks again when the clock screen is idle. Play details request missing firmware metadata when opened and offer a retry if the request fails. The play details disable swiping back from the time an install or update is queued until it finishes or fails. Start the download again after a restart.

The launcher selects the first valid `thumbnail_url` and `thumbnail_sha256` pair from the product's `extra_info`, then from its top-level fields. It verifies the downloaded bytes before decoding and caches the image by play, content digest and format version. Without a valid pair, it uses `icon_url`, with `icon_sha256` when available or the complete URL as the fallback cache key. Unread prefetches never displace existing entries. Demand-loaded covers and the catalog are written during idle time. The cache occupies the unused, 64 KiB-aligned tail of the launcher partition, not the Wi-Fi settings or installed app slots.

For covers, thumbnails and firmware downloads, virtual-hosted S3 URLs use the desktop community's CloudFront host with the original path and query. Nonmatching URLs, including R2, are unchanged. An initial firmware request that CloudFront rejects with HTTP 403 or 404 retries the original S3 URL before any firmware bytes are written. The rewrite does not change image cache keys or firmware verification.

For a cold/warm comparison, open the honeycomb at the same position with the same Wi-Fi. The serial log distinguishes HTTPS transfers, pending and Flash hits and gives separate durations for obtaining a firmware link, first data, reads, Flash erase and write, and installation finalization. Pending entries are not durable until their Flash write completes.

## Installation and compatibility

Sugarat Hardware Studio handles installation. First-time launcher installation changes partitions and system settings. It cannot convert arbitrary existing firmware into a managed application. Existing applications must have a separately reviewed launcher-compatible image.

At startup, the launcher verifies allocated app images before listing them. It releases slots with invalid images, including incomplete firmware left by an interrupted download, and keeps the app data. If verification cannot complete or a slot cannot be released safely, app storage is unavailable and the serial log reports the failure.

The standard bundled bootloader does not restore the partition table from the A/B journal automatically. The launcher records table updates in that journal, and the desktop refuses inconsistent table/journal state; interrupted writes require inspection or full-backup recovery. No automatic rollback is promised. High application-data storage is retained rather than reformatted; an absent or damaged filesystem is reported by its owning firmware and is not silently erased.

On startup, the launcher converts supported stock FAT12 volumes in `appdata` to its 16 MiB ESP-IDF wear-levelling layout before opening installed applications. It preserves the logical sectors, including stock media and other files. Supported sources are the raw FAT12 volume and the 13 MiB stock wear-levelled volume with verified duplicate state and no completed rotation. If copying is interrupted, keep the device powered and restart the launcher to resume from the last verified sector. For unrecognized layouts or inconsistent metadata, back up Flash over USB before servicing the badge.

Desktop-installed slots carry a `SGAPP001` record in their final 56 KiB: a 24-byte header contains the magic, little-endian JSON and JPEG lengths, a CRC-32 over both payloads, and one reserved word; UTF-8 JSON identifies the embedded project, community play, title and category, followed by the published baseline JPEG. The launcher checks lengths, CRC and project identity before using metadata. Older SDGOODS launchers may run the application without displaying this title or icon; their `SDGCOVER` format is separate. Community plays remain independent ESP-IDF images, not modules loaded into the launcher process.

## Source and licenses

`main/` contains the launcher, slot allocation and journal implementation. Board support comes from Hardware Studio's pinned product template; UI and Wi-Fi sources come from its reviewed component library. The upstream [LICENSE](LICENSE), [NOTICE](NOTICE), [LICENSING.md](LICENSING.md) and [TRADEMARK.md](TRADEMARK.md) accompany the project. Product copy uses Sugarat; `SDGOODS_LAUNCHER` remains the embedded identity that managed applications recognize.
