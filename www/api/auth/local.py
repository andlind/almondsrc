import json
import logging
from werkzeug.security import check_password_hash
from .base import AuthProvider

logger = logging.getLogger(__name__)


class LocalProvider(AuthProvider):
    name = "local"
    def __init__(self, users_file="/etc/almond/users.conf"):
        self.users_file = users_file

    def _load_users(self, path):
        users = {}
        try:
            with open(path, "r") as f:
                for line in f:
                    line = line.strip()
                    if not line:
                        continue
                    try:
                        entry = json.loads(line)
                        if not isinstance(entry, dict):
                            continue
                        for username, value in entry.items():
                            if isinstance(value, str):
                                users[username] = {
                                    "password_hash": value,
                                    "roles": ["operator"],
                                }
                            elif isinstance(value, dict):
                                pwd_hash = value.get("password") or value.get("hash")
                                roles = value.get("roles", []) or []
                                users[username] = {
                                    "password_hash": pwd_hash,
                                    "roles": roles,
                                }
                    except json.JSONDecodeError:
                        logger.warning("Skipped invalid JSON in the local credentials file.")
        except OSError:
            logger.warning("Could not read the local credentials file.")
        return users

    def authenticate(self, **kwargs):
        username = kwargs.get("username")
        password = kwargs.get("password")

        if not username or not password:
            return None

        user_record = self._load_users(self.users_file).get(username)
        if not user_record:
            return None

        stored_hash = user_record.get("password_hash")
        if not isinstance(stored_hash, str) or not stored_hash:
            return None

        try:
            if not check_password_hash(stored_hash, password):
                return None
        except (ValueError, TypeError):
            return None

        roles = user_record.get("roles", [])
        if not isinstance(roles, list) or not all(isinstance(role, str) for role in roles):
            return None

        # Return a token-like structure for consistency
        return {
            "username": username,
            "access_token": f"local-{username}",
            "refresh_token": None,
            "id_token": None,
            "provider": "local",
            "roles": roles,
        }

    def capabilities(self):
        return {
            "ropc": True,
            "redirect": False,
            "userinfo": False
        }

    def get_userinfo(self, token):
        #return {
        #    "preferred_username": token.get("username")
        #}
        return {}

    def logout_url(self, redirect_to="/"):
        return redirect_to
