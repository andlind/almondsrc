import os
import re
from urllib.parse import urlencode

from .oauth_code import OAuthCodeFlow


class OktaProvider(OAuthCodeFlow):
    name = "okta"
    login_scope = "openid profile offline_access"

    def __init__(self, domain, client_id, client_secret, redirect_uri):
        if not domain:
            raise ValueError("Configure OKTA_DOMAIN")
        server_id = os.environ.get("HOWRU_OKTA_AUTHORIZATION_SERVER_ID", "").strip() or "default"
        if not re.fullmatch(r"[A-Za-z0-9_-]+", server_id):
            raise ValueError("Configure an Okta custom authorization server ID")
        scope = os.environ.get("HOWRU_OKTA_ALMOND_SCOPE", "").strip() or None
        issuer = f"https://{domain.rstrip('/')}/oauth2/{server_id}"
        super().__init__(
            auth_url=issuer + "/v1/authorize", token_url=issuer + "/v1/token",
            client_id=client_id, client_secret=client_secret, redirect_uri=redirect_uri,
            issuer=issuer, jwks_url=issuer + "/v1/keys", almond_scope=scope,
        )
        self.almond_bearer_enabled = scope is not None

    def logout_url(self, redirect_to="/", id_token=None):
        if not id_token:
            return redirect_to
        return self.issuer + "/v1/logout?" + urlencode({
            "id_token_hint": id_token, "post_logout_redirect_uri": redirect_to,
        })
