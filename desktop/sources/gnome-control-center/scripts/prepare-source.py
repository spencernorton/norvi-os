#!/usr/bin/env python3
"""Verify the locked Ubuntu sources, then unpack with Ubuntu's patches applied."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import time
import urllib.error
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
RETRY_DELAYS = (5, 15)


def download(url, limit):
    """Fetch url, retrying a transient server or network failure twice."""
    for delay in (*RETRY_DELAYS, None):
        try:
            with urllib.request.urlopen(url, timeout=60) as response:
                return response.read(limit)
        except urllib.error.HTTPError as error:
            if error.code < 500 or delay is None:
                raise
        except urllib.error.URLError:
            if delay is None:
                raise
        print(f'Retrying {url} in {delay} s', flush=True)
        time.sleep(delay)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cache', type=Path, default=ROOT / 'work' / 'archives')
    parser.add_argument('--output', type=Path, default=ROOT / 'work' / 'source')
    parser.add_argument('--verify-only', action='store_true')
    args = parser.parse_args()
    lock = json.loads((ROOT / 'upstream.lock.json').read_text())
    args.cache.mkdir(parents=True, exist_ok=True)
    for item in lock['files']:
        path = args.cache / item['name']
        if not path.exists():
            data = download(lock['base_url'] + item['name'], 16 * 1024 * 1024 + 1)
            if len(data) > 16 * 1024 * 1024:
                raise SystemExit('Source archive exceeds download bound')
            temporary = path.with_suffix(path.suffix + '.part')
            temporary.write_bytes(data)
            if hashlib.sha256(data).hexdigest() != item['sha256']:
                temporary.unlink()
                raise SystemExit(f'Checksum mismatch: {item["name"]}')
            temporary.rename(path)
        if hashlib.sha256(path.read_bytes()).hexdigest() != item['sha256']:
            raise SystemExit(f'Checksum mismatch: {item["name"]}')
        if 'size' in item and path.stat().st_size != item['size']:
            raise SystemExit(f'Size mismatch: {item["name"]}')
        print(f'Verified {item["name"]}', flush=True)
    if args.verify_only:
        return
    if args.output.exists():
        raise SystemExit(f'Refusing to replace existing source tree: {args.output}')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    dsc = args.cache / lock['files'][0]['name']
    subprocess.run(['dpkg-source', '--no-check', '-x', str(dsc.resolve()), str(args.output.resolve())], check=True)


if __name__ == '__main__':
    main()
