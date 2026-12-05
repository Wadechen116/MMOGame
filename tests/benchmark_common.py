"""Identify the actual server binary before a benchmark starts."""

from datetime import datetime, timezone
import hashlib


def describe_binary(executable):
    digest = hashlib.sha256()
    with executable.open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(chunk)
    return {"executable": str(executable), "binary_sha256": digest.hexdigest(),
            "timestamp_utc": datetime.now(timezone.utc).isoformat()}
