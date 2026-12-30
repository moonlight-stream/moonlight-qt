import hashlib
import os
import sys
import platform
import urllib.parse
import urllib.request
import zipfile
import shutil

ASSETS = {
    "Darwin": (
        "mac",
        "https://github.com/moonlight-stream/moonlight-qt-deps/releases/download/v27/macOS-universal.zip",
        "8bf8a0dc4601ccc6efc79d227a292c53b0d22394f2ecdf3a42754cef3b91f459",
    ),
    "Linux": (
        "steamlink",
        "https://github.com/moonlight-stream/moonlight-qt-deps/releases/download/v27/steamlink.zip",
        "ad52c01eaa759ff391aaa93f880bc81f033f285e70ba33e8240eb8d159277813",
    ),
}

def get_platform_config():
    system = platform.system()
    if system in ASSETS:
        return ASSETS[system]

    print(f"Error: Unsupported platform ({system})")
    sys.exit(1)

def compute_sha256(file_path):
    sha256 = hashlib.sha256()
    with open(file_path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            sha256.update(chunk)
    return sha256.hexdigest()

def download_and_extract():
    subfolder, url, expected_hash = get_platform_config()
    asset_name = os.path.basename(urllib.parse.urlparse(url).path)

    target_dir = os.path.join(os.getcwd(), "libs", subfolder)

    if os.path.exists(target_dir):
        print("Cleaning target directory...")
        shutil.rmtree(target_dir)

    os.makedirs(target_dir, exist_ok=True)

    archive_path = os.path.join(target_dir, asset_name)

    print(f"Downloading {asset_name}...")
    try:
        urllib.request.urlretrieve(url, archive_path)
    except Exception as e:
        if os.path.exists(archive_path):
            os.remove(archive_path)
        print(f"Download failed: {e}")
        sys.exit(1)

    print(f"Verifying {asset_name}...")
    actual_hash = compute_sha256(archive_path)
    if actual_hash.lower() != expected_hash.lower():
        os.remove(archive_path)
        print(f"Error: SHA256 mismatch for {asset_name}: expected {expected_hash.lower()}, got {actual_hash.lower()}")
        sys.exit(1)

    print(f"Extracting {asset_name}...")
    with zipfile.ZipFile(archive_path, 'r') as zip_ref:
        zip_ref.extractall(target_dir)

    os.remove(archive_path)
    print(f"Dependencies successfully deployed")

if __name__ == "__main__":
    download_and_extract()