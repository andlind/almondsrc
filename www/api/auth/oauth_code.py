"""Authorization code flow with S256 PKCE and validated OpenID Connect identity."""

import base64
import hashlib
import logging
import os
import re
import secrets
import time
from urllib.parse import quote_plus, urlencode, urlsplit

import requests
from jose import JOSEError, jwt

from .base import AuthProvider

logger = logging.getLogger(__name__)
HTTP_TIMEOUT = (3, 5)


class OAuthCodeFlow(AuthProvider):
    token_auth_method = "client_secret_post"
    login_scope = "openid profile"
    almond_bearer_enabled = True

    def __init__(self, auth_url, token_url, client_id, client_secret, redirect_uri, *,
                 issuer, jwks_url, almond_scope=None, almond_audience=None):
        self.auth_url = auth_url
        self.token_url = token_url
        self.client_id = client_id
        self.client_secret = client_secret
        self.redirect_uri = redirect_uri
        self.issuer = issuer
        self.jwks_url = jwks_url
        if almond_scope is not None and not re.fullmatch(r"[\x21\x23-\x5b\x5d-\x7e]+", almond_scope):
            raise ValueError("Configure a single OAuth scope for the Almond API")
        self.almond_scope = almond_scope
        self.almond_audience = almond_audience
        for url in (auth_url, token_url, redirect_uri, issuer, jwks_url):
            parts = urlsplit(url or "")
            if not parts.hostname or parts.username is not None or (
                parts.scheme != "https"
                and not (parts.scheme == "http" and os.environ.get("HOWRU_ALLOW_INSECURE_OIDC") == "1")
            ):
                raise ValueError("OIDC URLs require HTTPS")

    def generate_pkce(self):
        verifier = secrets.token_urlsafe(48)
        digest = hashlib.sha256(verifier.encode("ascii")).digest()
        challenge = base64.urlsafe_b64encode(digest).rstrip(b"=").decode("ascii")
        return verifier, challenge

    @property
    def almond_token_binding(self):
        if self.almond_scope:
            return [self.issuer, self.client_id, self.almond_scope, self.almond_audience]
        return None

    def build_auth_redirect(self, state, challenge, nonce):
        params = {
            "response_type": "code",
            "client_id": self.client_id,
            "redirect_uri": self.redirect_uri,
            "scope": self.get_scope(),
            "state": state,
            "nonce": nonce,
            "code_challenge": challenge,
            "code_challenge_method": "S256",
        }
        if self.almond_audience:
            params["audience"] = self.almond_audience
        return self.auth_url + "?" + urlencode(params)

    def _exchange(self, data):
        auth = None
        if self.token_auth_method == "client_secret_basic":
            auth = (quote_plus(self.client_id), quote_plus(self.client_secret))
        else:
            data.update(client_id=self.client_id, client_secret=self.client_secret)
        try:
            response = requests.post(self.token_url, data=data, auth=auth, timeout=HTTP_TIMEOUT,
                                     allow_redirects=False)
            if response.status_code == 200:
                tokens = response.json()
                if isinstance(tokens, dict) and isinstance(tokens.get("access_token"), str):
                    return tokens if tokens["access_token"] else None
            logger.warning("OIDC %s exchange failed (HTTP %s)", self.name, response.status_code)
        except (requests.RequestException, ValueError):
            logger.warning("OIDC %s token endpoint unavailable or returned invalid data", self.name)
        return None

    def authenticate(self, **kwargs):
        code, verifier = kwargs.get("code"), kwargs.get("verifier")
        if not code or not verifier:
            return None
        return self._exchange({
            "grant_type": "authorization_code",
            "code": code,
            "redirect_uri": self.redirect_uri,
            "code_verifier": verifier,
        })

    def refresh(self, refresh_token):
        return self._exchange({"grant_type": "refresh_token", "refresh_token": refresh_token})

    def validate_identity(self, token_data, nonce):
        """Return claims only after signature, issuer, audience and nonce checks."""
        try:
            token = token_data["id_token"]
            header = jwt.get_unverified_header(token)
            kid = header.get("kid")
            if header.get("alg") != "RS256" or not kid:
                return None
            response = requests.get(self.jwks_url, timeout=HTTP_TIMEOUT, allow_redirects=False)
            if response.status_code != 200:
                return None
            keys = response.json()["keys"]
            candidates = [
                key for key in keys if isinstance(key, dict) and key.get("kid") == kid
                and key.get("kty") == "RSA" and key.get("use", "sig") == "sig"
                and key.get("alg", "RS256") == "RS256"
            ]
            if len(candidates) != 1:
                return None
            claims = jwt.decode(
                token, candidates[0], algorithms=["RS256"], issuer=self.issuer,
                audience=self.client_id, access_token=token_data.get("access_token"),
                options={"require_exp": True, "require_iat": True, "require_sub": True,
                         "require_aud": True, "require_iss": True, "leeway": 30},
            )
            audience = claims["aud"]
            if (isinstance(audience, list) and len(audience) > 1 and not claims.get("azp")) or (
                "azp" in claims and claims["azp"] != self.client_id
            ):
                return None
            if (not nonce or claims.get("nonce") != nonce or not claims["sub"]
                    or int(claims["iat"]) > time.time() + 30):
                return None
            return claims
        except (JOSEError, requests.RequestException, ValueError, TypeError, KeyError, AttributeError):
            logger.warning("OIDC %s identity validation failed", self.name)
            return None

    def logout_url(self, redirect_to="/", id_token=None):
        return redirect_to

    def get_scope(self):
        if self.almond_scope:
            return f"{self.login_scope} {self.almond_scope}"
        return self.login_scope
