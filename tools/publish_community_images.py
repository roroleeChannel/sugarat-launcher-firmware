#!/usr/bin/env python3
"""Prepare and publish images for official Sugarat plays with Python 3 and Pillow."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
from io import BytesIO
import json
from pathlib import Path
import sys
from threading import Lock
from time import sleep
from urllib.error import HTTPError
from urllib.parse import urlencode, urlsplit, urlunsplit
from urllib.request import HTTPRedirectHandler, Request, build_opener

from PIL import Image, ImageOps

ADMIN = "https://botadmin.sugarat.ai"
PUBLIC = "https://bot.sugarat.ai"
S3 = "draft-user.s3.us-east-2.amazonaws.com"
S3_PUT = "s3.us-east-2.amazonaws.com"
CDN = "dcts99982ui0s.cloudfront.net"
R2 = "pub-e9213ff7ca1945e29da8264df7d7b5df.r2.dev"
HARDWARE_ID = 2
SOURCE_LIMIT = 8 * 1024 * 1024
THUMBNAIL_SIDE = 112
THUMBNAIL_LIMIT = 6 * 1024
IMAGE_TYPES = {"JPEG": ("jpg", "image/jpeg"), "PNG": ("png", "image/png"),
               "WEBP": ("webp", "image/webp")}
UPDATE_FIELDS = ("name", "description", "category_id", "hardware_id", "chip_type", "status")
THUMBNAIL_FIELDS = ("thumbnail_url", "thumbnail_sha256")


class NoRedirect(HTTPRedirectHandler):
    """Keep admin credentials and signed PUTs at their original destinations."""

    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def http(url, *, method="GET", headers=None, body=None, limit=SOURCE_LIMIT):
    """Read a bounded response without exposing signed query strings in errors."""
    request_headers = {"User-Agent": "Sugarat-Community-Images/1.0", **(headers or {})}
    request = Request(url, data=body, headers=request_headers, method=method)
    target = urlsplit(url)
    retry_delays = (0, 1, 3) if method == "GET" or target.hostname in {S3, S3_PUT} else (0,)
    for delay in retry_delays:
        sleep(delay)
        try:
            with build_opener(NoRedirect()).open(request, timeout=20) as response:
                data = response.read(limit + 1)
                if len(data) > limit:
                    raise ValueError(f"{target.hostname}{target.path} exceeded {limit} bytes")
                return data, response.headers.get_content_type()
        except HTTPError as error:
            problem = f"HTTP {error.code}"
            if error.code not in {429, 500, 502, 503, 504}:
                break
        except OSError as error:
            problem = str(error)
    raise RuntimeError(f"{method} {target.hostname}{target.path}: {problem}") from None


def api(origin, path, *, headers=None, method="GET", body=None):
    """Return the data from a successful Sugarat API response."""
    request_headers = dict(headers or {})
    if body is not None:
        request_headers["Content-Type"] = "application/json"
        body = json.dumps(body).encode()
    payload = json.loads(http(origin + path, method=method, headers=request_headers, body=body)[0])
    if payload.get("code") != 0:
        raise RuntimeError(f"{method} {path}: API code {payload.get('code')}")
    return payload["data"]


def admin_headers():
    """Read the botadmin session cached by the Sugarat submission tool."""
    path = Path.home() / ".config/sugarat-submit/token.json"
    token = json.loads(path.read_text())
    if token.get("origin") != ADMIN or not token.get("token"):
        raise ValueError("Run sugarat-submit-play login for botadmin.sugarat.ai first")
    return {"X-Token": token["token"], "Authorization": "Bearer " + token["token"]}


def catalog():
    """Load the same anonymous catalog used by the launcher."""
    rows = {}
    page = 1
    while True:
        query = urlencode({"scope": "all", "hardware_id": HARDWARE_ID, "page": page, "page_size": 40})
        data = api(PUBLIC, f"/api/firmware/products?{query}")
        rows.update((row["id"], row) for row in data["items"])
        if len(rows) >= data["total"]:
            return rows
        if not data["items"]:
            raise RuntimeError("The public catalog ended before its reported total")
        page += 1


def asset_url(url, allowed_hosts):
    """Validate a public asset URL and return its parsed components."""
    parsed = urlsplit(url)
    if parsed.scheme != "https" or parsed.netloc not in allowed_hosts or not parsed.path.startswith("/"):
        raise ValueError("Unexpected image storage URL")
    return parsed


def cdn_url(url):
    """Use the launcher's CloudFront mapping for the Sugarat S3 bucket."""
    parsed = asset_url(url, {S3})
    return urlunsplit(parsed._replace(netloc=CDN, fragment=""))


def digest(data):
    return sha256(data).hexdigest()


def write_json(path, value):
    """Leave a complete checkpoint after each completed product or asset."""
    pending = path.with_suffix(".tmp")
    pending.write_text(json.dumps(value, indent=2, ensure_ascii=False) + "\n")
    pending.replace(path)


def make_thumbnail(source):
    """Encode a round-display-safe center crop as a baseline RGB JPEG."""
    image = ImageOps.exif_transpose(source).convert("RGBA")
    image = ImageOps.fit(image, (THUMBNAIL_SIDE, THUMBNAIL_SIDE), Image.Resampling.LANCZOS)
    background = Image.new("RGBA", image.size, "#08080c")
    background.alpha_composite(image)
    rgb = background.convert("RGB")
    for quality in (85, 80, 75, 70, 65, 60, 55, 50):
        output = BytesIO()
        rgb.save(output, format="JPEG", quality=quality, subsampling=2, optimize=True, progressive=False)
        if output.tell() <= THUMBNAIL_LIMIT:
            return output.getvalue()
    raise ValueError(f"Thumbnail could not fit {THUMBNAIL_LIMIT} bytes")


def prepare_product(work, product):
    product_id = product["id"]
    old_url = product["icon_url"]
    origin = asset_url(old_url, {S3, R2}).hostname
    source = http(cdn_url(old_url) if origin == S3 else old_url)[0]
    with Image.open(BytesIO(source)) as image:
        extension, mime = IMAGE_TYPES[image.format]
        thumbnail = make_thumbnail(image)
        cover_size = list(image.size)
    cover_name = f"{product_id}-cover.{extension}"
    thumbnail_name = f"{product_id}-thumbnail.jpg"
    (work / cover_name).write_bytes(source)
    (work / thumbnail_name).write_bytes(thumbnail)
    cover = {"file": cover_name, "size": len(source), "sha256": digest(source), "type": mime,
             "dimensions": cover_size}
    if origin == S3:
        cover["url"] = old_url
    print(f"{product_id} {product['name']}  {len(source):,} → {len(thumbnail):,} bytes", flush=True)
    return {"id": product_id, "name": product["name"], "old_url": old_url, "cover": cover,
            "thumbnail": {"file": thumbnail_name, "size": len(thumbnail),
                          "sha256": digest(thumbnail), "type": "image/jpeg"}}


def prepare(work, ids):
    """Stage source covers and thumbnails from the current public catalog."""
    rows = catalog()
    eligible = {key: row for key, row in rows.items()
                if row.get("is_official") and row.get("status") == "active"
                and (row.get("latest_firmware") or {}).get("firmware_type") == "ota"
                and row.get("product_key") != "sugarat_launcher"
                and (row.get("extra_info") or {}).get("play", {}).get("listed") is not False
                and row.get("icon_url")}
    if ids and not set(ids) <= eligible.keys():
        raise ValueError(f"Products outside the public official Sugarat OTA catalog: {set(ids) - eligible.keys()}")
    products = [eligible[key] for key in sorted(set(ids) if ids else eligible)]
    if not products:
        raise ValueError("No eligible products have covers")
    with ThreadPoolExecutor(max_workers=6) as pool:
        return list(pool.map(lambda row: prepare_product(work, row), products))


def verify_asset(asset):
    """Verify uploaded bytes and media type through the public CloudFront URL."""
    url = asset["url"]
    parsed = asset_url(url, {S3})
    if parsed.query or parsed.fragment or len(url.encode()) >= 200:
        raise ValueError("Public S3 URL must be unsigned and fit the launcher's URL buffer")
    data, mime = http(cdn_url(url))
    if digest(data) != asset["sha256"] or mime != asset["type"]:
        raise ValueError(f"CloudFront returned unexpected bytes or media type for {parsed.path}")


def upload_asset(work, asset, headers):
    """Upload via the cover service and verify its public CDN copy."""
    data = (work / asset["file"]).read_bytes()
    if len(data) != asset["size"] or digest(data) != asset["sha256"]:
        raise ValueError(f"Local asset changed: {asset['file']}")
    grant = api(ADMIN, "/api/admin/products/cover/presigned-put", headers=headers, method="POST",
                body={"filename": asset["file"], "file_type": asset["type"], "file_size": len(data)})
    target = asset_url(grant["url"], {S3, S3_PUT})
    public = asset_url(grant["file_url"], {S3})
    expected_path = public.path if target.hostname == S3 else "/draft-user" + public.path
    if target.path != expected_path:
        raise ValueError("S3 upload and public URL point to different objects")
    http(grant["url"], method="PUT", headers={"Content-Type": asset["type"]}, body=data)
    return grant["file_url"]


def publish_product(work, product, headers):
    """Refresh metadata, back it up, then update and read back the image fields."""
    path = f"/api/admin/products/{product['id']}"
    current = api(ADMIN, path, headers=headers)
    cover_url = product["cover"]["url"]
    thumbnail = product["thumbnail"]
    extra = current.get("extra_info") or {}
    desired = dict(zip(THUMBNAIL_FIELDS, (thumbnail["url"], thumbnail["sha256"])))
    if current["icon_url"] == cover_url and all(extra.get(key) == value for key, value in desired.items()):
        return
    if (current["icon_url"] != product["old_url"] or current["hardware_id"] != HARDWARE_ID
            or not current["is_official"] or current["status"] != "active"
            or extra.get("play", {}).get("listed") is False):
        raise ValueError(f"Product {product['id']} changed after preparation")
    backup = work / f"{product['id']}-before.json"
    if not backup.exists():
        write_json(backup, current)
    body = {key: current[key] for key in UPDATE_FIELDS}
    body.update(icon_url=cover_url, extra_info={**extra, **desired})
    api(ADMIN, path, headers=headers, method="PUT", body=body)
    stored = api(ADMIN, path, headers=headers)
    if any(stored.get(key) != value for key, value in body.items()):
        raise ValueError(f"Admin readback differs for product {product['id']}")


def verify_catalog(products):
    """Check that unauthenticated launchers receive both paths and the thumbnail digest."""
    rows = catalog()
    for product in products:
        row = rows.get(product["id"], {})
        thumbnail = product["thumbnail"]
        extra = row.get("extra_info") or {}
        if (row.get("icon_url") != product["cover"]["url"]
                or extra.get("thumbnail_url") != thumbnail["url"]
                or extra.get("thumbnail_sha256") != thumbnail["sha256"]):
            raise ValueError(f"Public catalog does not expose the new images for product {product['id']}")
    print(f"Verified {len(products)} products in the anonymous catalog")


def main():
    parser = argparse.ArgumentParser(description=__doc__, epilog=(
        "Run prepare, upload, publish in order with the same private run directory. "
        "Prepare reads public images and stages byte-preserved covers and 112px JPEG thumbnails. "
        "Upload creates S3 objects and verifies CloudFront. Publish updates community image metadata. "
        "The upload and publish stages use the cached sugarat-submit-play login."))
    parser.add_argument("stage", choices=("prepare", "upload", "publish", "verify"))
    parser.add_argument("work", type=Path, help="Private directory for images, manifest and product backups")
    parser.add_argument("--id", type=int, action="append", help="Process only this product ID (repeatable)")
    args = parser.parse_args()
    work = args.work
    manifest = work / "manifest.json"
    if args.stage == "prepare":
        work.mkdir(mode=0o700, parents=True, exist_ok=True)
        if manifest.exists():
            parser.error("prepare requires a new run directory")
        write_json(manifest, prepare(work, args.id))
        return
    all_products = json.loads(manifest.read_text())
    ids = set(args.id or ())
    products = [product for product in all_products if not ids or product["id"] in ids]
    if ids - {product["id"] for product in products}:
        parser.error("--id must exist in the manifest")
    if args.stage == "verify":
        verify_catalog(products)
        return
    headers = admin_headers()
    if args.stage == "upload":
        checkpoint = Lock()

        def upload_product(product):
            for kind in ("cover", "thumbnail"):
                asset = product[kind]
                if "url" not in asset:
                    url = upload_asset(work, asset, headers)
                    with checkpoint:
                        asset["url"] = url
                        write_json(manifest, all_products)
                verify_asset(asset)
                print(f"{product['id']} {kind} verified on CloudFront", flush=True)

        with ThreadPoolExecutor(max_workers=4) as pool:
            list(pool.map(upload_product, products))
        return

    def verify_product(product):
        for kind in ("cover", "thumbnail"):
            verify_asset(product[kind])

    def publish_verified_product(product):
        publish_product(work, product, headers)
        print(f"{product['id']} image metadata verified in botadmin", flush=True)

    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(verify_product, products))
        list(pool.map(publish_verified_product, products))
    verify_catalog(products)


if __name__ == "__main__":
    try:
        main()
    except (OSError, KeyError, RuntimeError, ValueError) as error:
        sys.exit(f"Image workflow failed: {error}")
