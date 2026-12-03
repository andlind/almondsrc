from urllib.parse import quote, urlencode

from .oauth_code import OAuthCodeFlow


class KeycloakProvider(OAuthCodeFlow):
    name = "keycloak"

    def __init__(self, frontend_base_url, backend_base_url, realm, client_id, client_secret, redirect_uri):
        path = "/realms/" + quote(realm, safe="")
        issuer = frontend_base_url.rstrip("/") + path
        backend = backend_base_url.rstrip("/") + path + "/protocol/openid-connect"
        super().__init__(
            auth_url=issuer + "/protocol/openid-connect/auth",
            token_url=backend + "/token",
            client_id=client_id, client_secret=client_secret, redirect_uri=redirect_uri,
            issuer=issuer, jwks_url=backend + "/certs",
        )

    def logout_url(self, redirect_to="/", id_token=None):
        query = {"client_id": self.client_id, "post_logout_redirect_uri": redirect_to}
        if id_token:
            query["id_token_hint"] = id_token
        return self.issuer + "/protocol/openid-connect/logout?" + urlencode(query)

    def get_scope(self):
        return "openid profile offline_access"
