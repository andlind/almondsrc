"""Expiration and refresh for tokens received directly from the provider."""

import math
import time

from jose import JWTError, jwt


def with_expiry(tokens):
    result = dict(tokens)
    try:
        seconds = float(result["expires_in"])
        if math.isfinite(seconds) and seconds >= 0:
            result["expires_at"] = time.time() + seconds
    except (KeyError, TypeError, ValueError, OverflowError):
        pass
    return result


def is_expired(token, leeway=30):
    """Read an expiry hint from an issued token. Identity validation is separate."""
    try:
        expiry = float(jwt.get_unverified_claims(token)["exp"])
        return not math.isfinite(expiry) or expiry <= time.time() + leeway
    except (JWTError, KeyError, TypeError, ValueError, OverflowError):
        return True


def ensure_fresh_tokens(provider, tokens):
    access = tokens.get("access_token")
    if not access:
        return None
    expiry = tokens.get("expires_at")
    if expiry is not None:
        try:
            expiry = float(expiry)
            fresh = math.isfinite(expiry) and expiry > time.time() + 30
        except (ValueError, TypeError, OverflowError):
            fresh = False
    else:
        fresh = not is_expired(access)
    if fresh:
        return tokens
    refresh = tokens.get("refresh_token")
    if not refresh:
        return None
    renewed = provider.refresh(refresh)
    if not renewed or not isinstance(renewed.get("access_token"), str) or not renewed["access_token"]:
        return None
    # Keep the original validated ID token for logout. Refresh responses
    # may omit both optional tokens. Only the access token gets a new expiry.
    updated = {"access_token": renewed["access_token"]}
    updated["refresh_token"] = renewed.get("refresh_token") or refresh
    updated["id_token"] = tokens.get("id_token")
    if "expires_in" in renewed:
        updated["expires_in"] = renewed["expires_in"]
    return with_expiry(updated)
