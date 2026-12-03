from urllib.parse import urlencode

from .oauth_code import OAuthCodeFlow


class Auth0Provider(OAuthCodeFlow):
    name = "auth0"

    def __init__(self, domain, client_id, client_secret, redirect_uri):
        issuer = "https://" + domain.rstrip("/") + "/"
        super().__init__(
            auth_url=issuer + "authorize", token_url=issuer + "oauth/token",
            client_id=client_id, client_secret=client_secret, redirect_uri=redirect_uri,
            issuer=issuer, jwks_url=issuer + ".well-known/jwks.json",
        )

    def logout_url(self, redirect_to="/", id_token=None):
        return self.issuer + "v2/logout?" + urlencode({
            "returnTo": redirect_to, "client_id": self.client_id,
        })

    def get_scope(self):
        return "openid profile offline_access"
