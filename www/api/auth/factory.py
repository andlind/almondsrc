import os

from api.auth.keycloak import KeycloakProvider
from api.auth.entra import EntraIDProvider
from api.auth.okta import OktaProvider
from api.auth.auth0 import Auth0Provider
from api.auth.local import LocalProvider

class ProviderFactory:
    @staticmethod
    def create(provider_name, redirect_enabled, config):
        provider_name = provider_name.strip().lower()
        if provider_name != "local" and not redirect_enabled:
            raise ValueError("External providers require authorization-code redirect login")
        if provider_name == "keycloak":
            return KeycloakProvider(
                frontend_base_url=config.PROVIDER_FRONTEND_BASE_URL,
                backend_base_url=config.PROVIDER_BACKEND_BASE_URL,
                realm=config.PROVIDER_REALM,
                client_id=config.PROVIDER_CLIENT_ID,
                client_secret=config.PROVIDER_CLIENT_SECRET,
                redirect_uri=config.PROVIDER_REDIRECT_URI,
            )

        if provider_name == "entra":
            return EntraIDProvider(
                tenant_id=config.PROVIDER_TENANT_ID,
                client_id=config.PROVIDER_CLIENT_ID,
                client_secret=config.PROVIDER_CLIENT_SECRET,
                redirect_uri=config.PROVIDER_REDIRECT_URI
            )

        if provider_name == "okta":
            return OktaProvider(
                domain=os.environ.get("OKTA_DOMAIN") or getattr(config, "OKTA_DOMAIN", None),
                client_id=config.PROVIDER_CLIENT_ID,
                client_secret=config.PROVIDER_CLIENT_SECRET,
                redirect_uri=config.PROVIDER_REDIRECT_URI
            )

        if provider_name == "auth0":
            return Auth0Provider(
                domain=os.environ.get("AUTH0_DOMAIN") or getattr(config, "AUTH0_DOMAIN", None),
                client_id=config.PROVIDER_CLIENT_ID,
                client_secret=config.PROVIDER_CLIENT_SECRET,
                redirect_uri=config.PROVIDER_REDIRECT_URI
            )

        if provider_name == "local":
            return LocalProvider(users_file=config.LOCAL_USERS)

        raise ValueError(f"Unknown provider: {provider_name}")
