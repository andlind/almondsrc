#!/usr/bin/python3
"""
Login Handler Module - Cleaner authentication and authorization logic
Separates concerns: authentication, role extraction, and session management
"""

from functools import wraps
from flask import session, abort, current_app, g
from api.auth.session_store import discard_tokens, get_tokens, save_tokens
import logging

logger = logging.getLogger(__name__)

SESSION_VERSION = 2


# ============================================================================
# ROLE MANAGEMENT
# ============================================================================

def user_has_role(required_role):
    """
    Check if the current user has a specific role.
    
    Args:
        required_role (str): Role name to check
        
    Returns:
        bool: True if user has the role, False otherwise
    """
    user = session.get("user", {})
    user_roles = user.get("roles", [])
    return required_role in user_roles


def user_has_any_role(required_roles):
    """
    Check if the current user has any of the specified roles.
    
    Args:
        required_roles (list): List of role names to check
        
    Returns:
        bool: True if user has at least one of the roles
    """
    user = session.get("user", {})
    user_roles = user.get("roles", [])
    return any(role in user_roles for role in required_roles)


def get_user_roles():
    """
    Get all roles for the current user.
    
    Returns:
        list: List of role names for current user, or empty list if not logged in
    """
    user = session.get("user", {})
    return user.get("roles", [])


def is_admin(user_dict):
    """
    Check if user has admin rights (has 'admin' role).
    
    Args:
        user_dict (dict): User dictionary from session
        
    Returns:
        bool: True if user is admin
    """
    roles = user_dict.get("roles", [])
    return isinstance(roles, list) and ("admin" in roles or (
        user_dict.get("provider", "local") == "local" and "realm_admin" in roles
    ))


# ============================================================================
# AUTHENTICATION LOGIC
# ============================================================================

def handle_oauth_login(provider, token_data, nonce):
    """Build a HowRU identity only from the provider's verified ID token."""
    claims = provider.validate_identity(token_data, nonce)
    if claims is None:
        return None

    roles = claims.get(getattr(provider, "roles_claim", "roles"), [])
    roles = set(role for role in roles if isinstance(role, str)) if isinstance(roles, list) else set()
    if provider.name == "keycloak":
        # Keycloak realm roles and roles for other clients are not HowRU roles.
        clients = claims.get("resource_access")
        client = clients.get(provider.client_id) if isinstance(clients, dict) else None
        client_roles = client.get("roles", []) if isinstance(client, dict) else []
        roles = {role for role in client_roles if isinstance(role, str)} if isinstance(client_roles, list) else set()
    # External mappings are keyed by (issuer, subject), not display name.
    mapping = getattr(provider, "role_mapping", {})
    mapped = mapping.get((claims["iss"], claims["sub"]), [])
    if isinstance(mapped, (list, tuple, set)):
        roles.update(role for role in mapped if isinstance(role, str))

    username = claims.get("preferred_username") or claims.get("email") or claims["sub"]
    return {
        "username": username if isinstance(username, str) else claims["sub"],
        "provider": provider.name,
        "source": "external",
        "roles": sorted(roles),
        "issuer": claims["iss"],
        "subject": claims["sub"],
    }


def handle_local_login(username, roles=None):
    """
    Handle local authentication and create session.
    
    Args:
        username (str): Local username
        roles (list, optional): Roles assigned to the local user
        
    Returns:
        dict: User session dictionary
    """
    if roles is None:
        roles = ["admin"]

    user_session = {
        "username": username,
        "provider": "local",
        "source": "local",
        "roles": roles,
    }

    logger.info(f"User '{username}' logged in locally")
    return user_session


def create_session(user_dict, tokens_dict=None, *, two_factor_verified=False):
    """Stage a first-factor login, or activate a verified/basic session."""
    if str(current_app.config.get("AUTH_TYPE", "")).lower() == "2fa" and not two_factor_verified:
        discard_tokens()
        from api.auth2fa import begin_two_factor_login
        return begin_two_factor_login(user_dict, tokens_dict)

    discard_tokens()
    token_id = save_tokens(user_dict["provider"], tokens_dict) if tokens_dict else None
    session.clear()
    session["login"] = "true"
    session["howru_auth_version"] = SESSION_VERSION
    session["user"] = user_dict
    if token_id:
        session["oauth_session_id"] = token_id
    if two_factor_verified:
        session["authenticated"] = True
        session["two_factor_user"] = user_dict["username"]
        session["two_factor_provider"] = user_dict.get("provider", "local")
    logger.debug("Session created for user %r", user_dict.get("username"))
    return True


def clear_session():
    """Clear user session."""
    username = session.get("user", {}).get("username", "unknown")
    try:
        discard_tokens()
    finally:
        session.clear()
    logger.info(f"Session cleared for user '{username}'")


def is_logged_in():
    """Require a matching second-factor proof whenever application 2FA is on."""
    user = session.get("user")
    if (session.get("login") != "true" or session.get("howru_auth_version") != SESSION_VERSION
            or not isinstance(user, dict)):
        return False
    if user.get("provider", "local") != "local":
        session_id = session.get("oauth_session_id")
        if not session_id:
            return False
        if getattr(g, "howru_checked_session", None) != session_id:
            g.howru_session_available = get_tokens() is not None
            g.howru_checked_session = session_id
        if not g.howru_session_available:
            return False
    if str(current_app.config.get("AUTH_TYPE", "")).lower() == "2fa":
        return (
            session.get("authenticated") is True
            and session.get("two_factor_user") == user.get("username")
            and session.get("two_factor_provider") == user.get("provider", "local")
        )
    return True


def get_current_user():
    """
    Get current logged-in user information.
    
    Returns:
        dict: User dictionary or None if not logged in
    """
    if is_logged_in():
        return session.get("user")
    return None


# ============================================================================
# AUTHORIZATION DECORATORS
# ============================================================================

def require_login(f):
    """
    Decorator to require user login for a route.
    Returns 403 if user is not logged in.
    
    Usage:
        @require_login
        def my_route():
            ...
    """
    @wraps(f)
    def decorated_function(*args, **kwargs):
        if not is_logged_in():
            logger.warning("Unauthorized access attempt - user not logged in")
            abort(403)
        return f(*args, **kwargs)
    return decorated_function


def require_role(required_role):
    """
    Decorator to require a specific role for a route.
    Returns 403 if user doesn't have the required role.
    
    Usage:
        @require_role('admin')
        def admin_only_route():
            ...
    """
    def decorator(f):
        @wraps(f)
        def decorated_function(*args, **kwargs):
            if not is_logged_in():
                logger.warning("Unauthorized access attempt - user not logged in")
                abort(403)
            
            if not user_has_role(required_role):
                user = get_current_user()
                logger.warning(f"Unauthorized access - user '{user.get('username')}' lacks required role '{required_role}'")
                abort(403)
            
            return f(*args, **kwargs)
        return decorated_function
    return decorator


def require_any_role(*required_roles):
    """
    Decorator to require any of multiple roles for a route.
    Returns 403 if user doesn't have at least one of the required roles.
    
    Usage:
        @require_any_role('admin', 'operator')
        def management_route():
            ...
    """
    def decorator(f):
        @wraps(f)
        def decorated_function(*args, **kwargs):
            if not is_logged_in():
                logger.warning("Unauthorized access attempt - user not logged in")
                abort(403)
            
            if not user_has_any_role(list(required_roles)):
                user = get_current_user()
                logger.warning(f"Unauthorized access - user '{user.get('username')}' lacks any of required roles {required_roles}")
                abort(403)
            
            return f(*args, **kwargs)
        return decorated_function
    return decorator


def require_admin(f):
    """
    Decorator to require admin role for a route.
    Returns 403 if user is not admin.
    
    Usage:
        @require_admin
        def admin_panel():
            ...
    """
    @wraps(f)
    def decorated_function(*args, **kwargs):
        if not is_logged_in():
            logger.warning("Unauthorized access attempt - user not logged in")
            abort(403)
        
        user = get_current_user()
        if not is_admin(user):
            logger.warning(f"Unauthorized access - user '{user.get('username')}' is not admin")
            abort(403)
        
        return f(*args, **kwargs)
    return decorated_function


def check_authorization(required_roles):
    """
    Check if user has authorization for an action (can be used in inline code).
    Raises 403 if not authorized.
    
    Args:
        required_roles (list or str): Single role or list of roles required
        
    Returns:
        bool: True if authorized
        
    Raises:
        HTTPException: 403 Forbidden if not authorized
    """
    if not is_logged_in():
        logger.warning("Authorization check failed - user not logged in")
        abort(403)
    
    if isinstance(required_roles, str):
        required_roles = [required_roles]
    
    if not user_has_any_role(required_roles):
        user = get_current_user()
        logger.warning(f"Authorization check failed - user '{user.get('username')}' lacks required roles")
        abort(403)
    
    return True
