"""Release gate for repository-owned probes; constants come from the Shared manifest.

There is no client override for the server's required build. Probes must be
updated together with the published client rather than impersonating any build.
"""
from pathlib import Path
import asyncio
import re
import struct


def _manifest():
    text = (Path(__file__).resolve().parents[1] / "Shared/ClientReleaseRules.h").read_text(encoding="utf-8")
    values = []
    for name in ("kHelloMagic", "kReleaseProtocolVersion", "kClientBuildId"):
        match = re.search(r"\b" + name + r"\s*=\s*(0x[0-9a-fA-F]+|[0-9]+)\s*;", text)
        if not match:
            raise RuntimeError("invalid Shared release manifest: " + name)
        value = int(match.group(1), 0)
        if not 0 < value <= 0xFFFFFFFF:
            raise RuntimeError("release manifest value outside uint32 range")
        values.append(value)
    return tuple(values)


MAGIC, RELEASE, BUILD = _manifest()


def hello_body():
    return struct.pack("<III", MAGIC, RELEASE, BUILD)


def check_result(body):
    if len(body) != 9:
        raise AssertionError("invalid release HelloResult length")
    code, release, required_build = struct.unpack("<BII", body)
    if code != 0:
        raise AssertionError("client update required or Hello malformed (status=%d release=%d build=%d)" %
                             (code, release, required_build))
    if release != RELEASE or required_build != BUILD:
        raise AssertionError("server accepted a different release/build")


async def async_hello(reader, writer, timeout):
    async def exchange():
        body = hello_body()
        writer.write(struct.pack("<HI", 44, len(body)) + body)
        await writer.drain()
        opcode, size = struct.unpack("<HI", await reader.readexactly(6))
        if opcode != 1048 or size != 9:
            raise AssertionError("expected exact release HelloResult before authentication")
        check_result(await reader.readexactly(size))
    await asyncio.wait_for(exchange(), timeout)
