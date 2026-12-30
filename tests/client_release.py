"""Release gate for repository-owned probes; constants come from the Shared manifest.

There is no client override for the server's required build. Probes must be
updated together with the published client rather than impersonating any build.
"""
from pathlib import Path
import asyncio
import re
import struct


_LITERAL = r"(0x[0-9a-fA-F]+|[0-9]+)[uU]?"
_IDENT = r"([A-Za-z_][A-Za-z0-9_]*(?:::[A-Za-z_][A-Za-z0-9_]*)*)"


def _shared_text(shared):
    """All Shared headers; constants may be defined in any included header."""
    return "\n".join(p.read_text(encoding="utf-8") for p in sorted(shared.glob("*.h")))


def _resolve(text, name, seen=()):
    """Resolve a constant to an integer: a literal, a `#define` default, or another constant."""
    short = name.split("::")[-1]
    if short in seen:
        raise RuntimeError("invalid Shared release manifest: cyclic definition of " + short)
    patterns = (r"\b" + re.escape(short) + r"\s*=\s*(?:" + _LITERAL + r"|" + _IDENT + r")\s*;",
                r"^\s*#\s*define\s+" + re.escape(short) + r"\s+(?:" + _LITERAL + r"|" + _IDENT + r")\s*(?://.*)?$")
    for pattern in patterns:
        match = re.search(pattern, text, re.MULTILINE)
        if match:
            if match.group(1):
                return int(match.group(1), 0)
            return _resolve(text, match.group(2), seen + (short,))
    raise RuntimeError("invalid Shared release manifest: cannot determine " + name +
                       " (expected an integer literal, #define default or named constant in Shared/*.h)")


def _manifest():
    text = _shared_text(Path(__file__).resolve().parents[1] / "Shared")
    values = []
    for name in ("kHelloMagic", "kReleaseProtocolVersion", "kClientBuildId"):
        value = _resolve(text, name)
        if not 0 < value <= 0xFFFFFFFF:
            raise RuntimeError("release manifest value outside uint32 range: " + name)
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
