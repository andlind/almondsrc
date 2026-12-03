import os
from urllib.parse import urlencode, urlsplit
from uuid import UUID

from .oauth_code import OAuthCodeFlow


def _configured_almond_scope():
    scope = os.environ.get("HOWRU_ENTRA_ALMOND_SCOPE", "").strip()
    if not scope:
        return None

    if any(not 33 <= ord(char) <= 126 for char in scope) or "?" in scope or "#" in scope:
        raise ValueError("HOWRU_ENTRA_ALMOND_SCOPE must be one fully qualified delegated scope")
    parts = urlsplit(scope)
    if (parts.scheme not in {"api", "https"} or not parts.hostname or parts.username is not None
            or parts.path.rsplit("/", 1)[-1] in {"", ".default"}):
        raise ValueError("HOWRU_ENTRA_ALMOND_SCOPE must be a delegated permission URI")
    return scope


class EntraIDProvider(OAuthCodeFlow):
    name = "entra"

    def __init__(self, tenant_id, client_id, client_secret, redirect_uri):
        # Validate a tenant-specific issuer using the directory's immutable ID.
        tenant = str(UUID(tenant_id))
        base = f"https://login.microsoftonline.com/{tenant}"
        self.end_session_url = base + "/oauth2/v2.0/logout"
        self.almond_api_scope = _configured_almond_scope()
        super().__init__(
            auth_url=base + "/oauth2/v2.0/authorize",
            token_url=base + "/oauth2/v2.0/token",
            client_id=client_id, client_secret=client_secret, redirect_uri=redirect_uri,
            issuer=base + "/v2.0", jwks_url=base + "/discovery/v2.0/keys",
        )

    def logout_url(self, redirect_to="/", id_token=None):
        return self.end_session_url + "?" + urlencode({"post_logout_redirect_uri": redirect_to})

    @property
    def almond_token_binding(self):
        if self.almond_api_scope:
            return [self.issuer, self.client_id, self.almond_api_scope]
        return None

    def get_scope(self):
        scopes = "openid profile offline_access"
        if self.almond_api_scope:
            return f"{scopes} {self.almond_api_scope}"
        return scopes

    def _exchange(self, data):
        if self.almond_api_scope:
            scope = self.almond_api_scope if data["grant_type"] == "refresh_token" else self.get_scope()
            data = dict(data, scope=scope)
        return super()._exchange(data)
