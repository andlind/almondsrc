from urllib.parse import urlencode

from .oauth_code import OAuthCodeFlow


class OktaProvider(OAuthCodeFlow):
    name = "okta"

    def __init__(self, domain, client_id, client_secret, redirect_uri):
        issuer = "https://" + domain.rstrip("/") + "/oauth2/default"
        super().__init__(
            auth_url=issuer + "/v1/authorize", token_url=issuer + "/v1/token",
            client_id=client_id, client_secret=client_secret, redirect_uri=redirect_uri,
            issuer=issuer, jwks_url=issuer + "/v1/keys",
        )

    def logout_url(self, redirect_to="/", id_token=None):
        if not id_token:
            return redirect_to
        return self.issuer + "/v1/logout?" + urlencode({
            "id_token_hint": id_token, "post_logout_redirect_uri": redirect_to,
        })

    def get_scope(self):
        return "openid profile offline_access"
