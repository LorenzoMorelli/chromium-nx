#!/usr/bin/env python3
"""
Fetches Google's Widevine CDM for Linux on arm64, the way Chrome's component
updater does, and writes libwidevinecdm.so and its manifest.json to a folder.

    python3 gx/fetch-widevine.py <folder>

Widevine is Google's and is not to be passed on: this is for one's own console.
"""
import hashlib
import io
import json
import sys
import urllib.request
import zipfile

APP_ID = "oimompecagnajdejgnnjijobebaeigek"
CHROME_VERSION = "154.0.8037.92"
REQUEST = {
    "request": {
        "protocol": "3.1", "@os": "linux", "@updater": "chromium", "acceptformat": "crx3",
        "arch": "arm64", "nacl_arch": "arm64", "prodversion": CHROME_VERSION,
        "updaterversion": CHROME_VERSION,
        "os": {"platform": "Linux", "arch": "arm64", "version": "6.12"},
        "app": [{"appid": APP_ID, "version": "0.0.0.0", "updatecheck": {}}],
    }
}


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__.strip())
    out = sys.argv[1]
    request = urllib.request.Request(
        "https://update.googleapis.com/service/update2/json",
        json.dumps(REQUEST).encode(), {"Content-Type": "application/json"})
    with urllib.request.urlopen(request, timeout=60) as r:
        # The answer starts with a line that keeps it from being run as script.
        answer = json.loads(r.read().decode().split("\n", 1)[1])
    check = answer["response"]["app"][0]["updatecheck"]
    if check.get("status") != "ok":
        sys.exit("no Widevine for Linux on arm64: %s" % check)
    package = check["manifest"]["packages"]["package"][0]
    base = next(u["codebase"] for u in check["urls"]["url"] if u["codebase"].startswith("https://"))
    print("Widevine %s: %s" % (check["manifest"]["version"], package["name"]))
    with urllib.request.urlopen(base + package["name"], timeout=300) as r:
        crx = r.read()
    if hashlib.sha256(crx).hexdigest() != package["hash_sha256"]:
        sys.exit("the download does not have the hash the server gave")
    # A CRX3 is a zip with a header in front, which zipfile reads past.
    with zipfile.ZipFile(io.BytesIO(crx)) as z:
        names = z.namelist()
        lib = next(n for n in names if n.endswith("linux_arm64/libwidevinecdm.so"))
        for name, dest in ((lib, "libwidevinecdm.so"), ("manifest.json", "manifest.json")):
            with open("%s/%s" % (out, dest), "wb") as f:
                f.write(z.read(name))
    print("in %s: libwidevinecdm.so, manifest.json" % out)


main()
