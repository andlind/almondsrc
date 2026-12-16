import os
from urllib.parse import urlencode

from .oauth_code import OAuthCodeFlow


class Auth0Provider(OAuthCodeFlow):
    name = "auth0"
    login_scope = "openid profile offline_access"

    def __init__(self, domain, client_id, client_secret, redirect_uri):
        if not domain:
            raise ValueError("Configure AUTH0_DOMAIN")
        audience = os.environ.get("HOWRU_AUTH0_ALMOND_AUDIENCE", "").strip() or None
        scope = os.environ.get("HOWRU_AUTH0_ALMOND_SCOPE", "").strip() or None
        if bool(audience) != bool(scope):
            raise ValueError("Configure both the Auth0 Almond API audience and scope")
        if audience and (audience == client_id or any(not 33 <= ord(char) <= 126 for char in audience)):
            raise ValueError("Configure an Auth0 API audience distinct from the OIDC client ID")
        issuer = "https://" + domain.rstrip("/") + "/"
        super().__init__(
            auth_url=issuer + "authorize", token_url=issuer + "oauth/token",
            client_id=client_id, client_secret=client_secret, redirect_uri=redirect_uri,
            issuer=issuer, jwks_url=issuer + ".well-known/jwks.json",
            almond_scope=scope, almond_audience=audience,
        )
        self.almond_bearer_enabled = scope is not None

    def logout_url(self, redirect_to="/", id_token=None):
        return self.issuer + "v2/logout?" + urlencode({
            "returnTo": redirect_to, "client_id": self.client_id,
        })
