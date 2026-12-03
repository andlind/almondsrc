"""Shared server-side OAuth transactions and encrypted provider tokens."""

import base64
from contextlib import contextmanager
import hashlib
import json
import logging
import os
import secrets
import sqlite3
import time

from cryptography.fernet import Fernet, InvalidToken
from flask import abort, current_app, session

from .token_utils import ensure_fresh_tokens, with_expiry

logger = logging.getLogger(__name__)
LOGIN_TTL = 300
SESSION_TTL = 8 * 60 * 60


def _cipher():
    key = current_app.secret_key
    if isinstance(key, str):
        key = key.encode()
    if not key or len(key) < 32:
        abort(503, description="Configure a persistent HowRU session secret.")
    return Fernet(base64.urlsafe_b64encode(hashlib.sha256(b"HowRU OAuth storage\x00" + key).digest()))


@contextmanager
def _database(write=False):
    path = current_app.config.get("HOWRU_OAUTH_STATE_FILE") or os.environ.get(
        "HOWRU_OAUTH_STATE_FILE", "/etc/almond/howru-oauth-state.sqlite3"
    )
    try:
        fd = os.open(path, os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
        try:
            os.fchmod(fd, 0o600)
        finally:
            os.close(fd)
        connection = sqlite3.connect(path, timeout=12)
        try:
            connection.execute(
                "CREATE TABLE IF NOT EXISTS oauth_state "
                "(id TEXT PRIMARY KEY, expires REAL NOT NULL, payload BLOB NOT NULL)"
            )
            if write:
                connection.execute("BEGIN IMMEDIATE")
            with connection:
                yield connection
        finally:
            connection.close()
    except (OSError, sqlite3.Error):
        logger.exception("Could not access the HowRU OAuth session store")
        abort(503, description="Could not access the HowRU OAuth session store.")


def _encode(data):
    return _cipher().encrypt(json.dumps(data).encode())


def _read(db, key):
    row = db.execute(
        "SELECT payload FROM oauth_state WHERE id = ? AND expires > ?", (key, time.time())
    ).fetchone()
    if row is None:
        return None
    try:
        return json.loads(_cipher().decrypt(row[0]))
    except (InvalidToken, ValueError):
        return None


def _save(key, data, ttl):
    payload = _encode(data)
    now = time.time()
    with _database(write=True) as db:
        db.execute("DELETE FROM oauth_state WHERE expires <= ?", (now,))
        db.execute(
            "INSERT INTO oauth_state (id, expires, payload) VALUES (?, ?, ?)",
            (key, now + ttl, payload),
        )


def save_login(state, transaction):
    _save("login:" + state, transaction, LOGIN_TTL)


def consume_login(state):
    key = "login:" + state
    with _database(write=True) as db:
        data = _read(db, key)
        db.execute("DELETE FROM oauth_state WHERE id = ?", (key,))
    return data


def save_tokens(provider, tokens):
    session_id = secrets.token_urlsafe(32)
    stored_tokens = with_expiry(tokens)
    binding = stored_tokens.pop("almond_token_binding", None)
    _save("session:" + session_id, {"provider": provider, "tokens": stored_tokens,
                                    "almond_token_binding": binding}, SESSION_TTL)
    return session_id


def get_tokens(provider=None, refresh=False):
    session_id = session.get("oauth_session_id")
    if not isinstance(session_id, str):
        return None
    key = "session:" + session_id
    with _database(write=refresh) as db:
        record = _read(db, key)
        if record is None:
            return None
        if not refresh:
            return record["tokens"]
        if (provider is None or record["provider"] != provider.name
                or record.get("almond_token_binding") != getattr(provider, "almond_token_binding", None)):
            return None
        tokens = record["tokens"]
        # Serialize refreshes across Gunicorn workers so a rotated token is used once.
        updated = ensure_fresh_tokens(provider, tokens)
        if updated is not None and updated is not tokens:
            record["tokens"] = updated
            db.execute("UPDATE oauth_state SET payload = ? WHERE id = ?", (_encode(record), key))
        return updated


def discard_tokens():
    session_id = session.pop("oauth_session_id", None)
    if isinstance(session_id, str):
        with _database(write=True) as db:
            db.execute("DELETE FROM oauth_state WHERE id = ?", ("session:" + session_id,))
