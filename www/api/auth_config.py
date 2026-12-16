from dotenv import load_dotenv
import os

load_dotenv()

KEYCLOAK_TOKEN_URL = os.getenv("KEYCLOAK_TOKEN_URL")
KEYCLOAK_USERINFO_URL = os.getenv("KEYCLOAK_USERINFO_URL")
KEYCLOAK_CLIENT_ID = os.getenv("KEYCLOAK_CLIENT_ID")
KEYCLOAK_CLIENT_SECRET = os.getenv("KEYCLOAK_CLIENT_SECRET")
AUTH_PROVIDER_NAME = "keycloak"
LOCAL_USERS = "/etc/almond/users.conf"
PROVIDER_FRONTEND_BASE_URL = os.getenv("PROVIDER_FRONTEND_BASE_URL", "http://localhost:8089")
PROVIDER_BACKEND_BASE_URL = os.getenv("PROVIDER_BACKEND_BASE_URL", "http://host.docker.internal:8089")
PROVIDER_REALM = os.getenv("PROVIDER_REALM", "almondmonitor")
PROVIDER_CLIENT_ID = os.getenv("PROVIDER_CLIENT_ID", "almondadmin")
# The client secret is only read from the environment (or .env), never from source.
PROVIDER_CLIENT_SECRET = os.getenv("PROVIDER_CLIENT_SECRET", "")
PROVIDER_AUTH_URL = os.getenv("PROVIDER_AUTH_URL", "http://localhost:8089/realms/almondmonitor/protocol/openid-connect/auth")
PROVIDER_TOKEN_URL = os.getenv("PROVIDER_TOKEN_URL", "http://host.docker.internal:8089/realms/almondmonitor/protocol/openid-connect/token")
PROVIDER_REDIRECT_URI = os.getenv("PROVIDER_REDIRECT_URI", "http://localhost:8015/callback")
