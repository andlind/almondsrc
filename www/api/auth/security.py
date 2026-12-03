"""Browser request checks for the admin and login routes."""

import hmac
import os
from urllib.parse import urlsplit

from flask import abort, request


def origin(url):
    try:
        parts = urlsplit(url)
        if parts.scheme not in ("http", "https") or not parts.hostname or parts.username is not None:
            return None
        port = parts.port or (443 if parts.scheme == "https" else 80)
        return parts.scheme, parts.hostname.lower(), port
    except (TypeError, ValueError):
        return None


def require_same_origin():
    """Reject browser POSTs without a matching Origin or Referer."""
    expected = origin(os.environ.get("HOWRU_PUBLIC_ORIGIN") or request.host_url)
    source = request.headers.get("Origin")
    actual = origin(source if source is not None else request.headers.get("Referer", ""))
    if expected is None or actual != expected:
        abort(403, description="Submit this form from the HowRU administration page.")


def state_matches(expected, supplied):
    return bool(expected and supplied and hmac.compare_digest(expected.encode(), supplied.encode()))
