"""Server-side Creality WebRTC source for Home Assistant's go2rtc provider."""

from ipaddress import IPv4Address


def stream_url(entry):
    if not entry or entry.domain != "moonraker":
        return None
    try:
        host = IPv4Address(
            entry.data.get("url") or entry.data.get("host") or entry.data.get("ip")
        )
    except ValueError:
        return None
    if (
        not host.is_private
        or host.is_loopback
        or host.is_link_local
        or host.is_reserved
        or host.is_unspecified
    ):
        return None
    return (
        f"webrtc:http://{host}:4409/creality-camera/call/webrtc_local#format=creality"
    )
