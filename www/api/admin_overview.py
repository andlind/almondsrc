"""Read-only data for the authenticated administration overview (Python 3.9+)."""
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import time

import psutil
from flask import jsonify, url_for


STATES = {0: "ok", 1: "warning", 2: "critical", 3: "unknown"}
PRIORITY = {"critical": 0, "warning": 1, "unknown": 2}


def _iso(timestamp):
    return datetime.fromtimestamp(timestamp, timezone.utc).isoformat()


def _status(check):
    value = check.get("pluginStatusCode")
    if value is not None:
        # A malformed explicit code must never turn into an OK result.
        return {
            "0": "ok", "1": "warning", "2": "critical", "3": "unknown"
        }.get(str(value).strip(), "unknown")
    label = str(check.get("pluginStatus", "")).strip().lower()
    return label if label in STATES.values() else "unknown"


def summarize(data, host_fallback="This node", metrics_url=None):
    """Count the actual check records; do not parse the old summary sentence."""
    result = {
        "host": host_fallback, "state": "unavailable", "available": False,
        "headline": "MONITORING DATA UNAVAILABLE", "total": 0,
        "counts": {name: 0 for name in STATES.values()}, "issues": [],
        "issue_count": 0, "ok_percentage": 0, "last_check": None,
        "message": "Waiting for a readable monitoring data file.",
    }
    if not isinstance(data, dict):
        return result
    host = data.get("host")
    if isinstance(host, dict) and isinstance(host.get("name"), str):
        result["host"] = host["name"] or host_fallback
    checks = data.get("monitoring")
    if not isinstance(checks, list):
        return result
    if any(isinstance(c, dict) and c.get("pluginName") == "Not loaded" for c in checks):
        result["message"] = "The monitoring agent has not reported its checks yet."
        return result
    result["available"] = True
    dates = []
    for position, raw in enumerate(checks):
        check = raw if isinstance(raw, dict) else {}
        state = _status(check)
        result["counts"][state] += 1
        last_run = check.get("lastRun")
        if isinstance(last_run, str) and last_run.strip():
            dates.append(last_run)
        if state == "ok":
            continue
        index = str(check.get("name") or "")
        safe_index = index and index not in (".", "..") and not any(c in index for c in ("/", "\\", "\x00"))
        result["issues"].append({
            "key": str(position) + ":" + index,
            "name": str(check.get("pluginName") or index or "Unrecognized check"),
            "index": index, "state": state, "status": state.upper(),
            "output": str(check.get("pluginOutput") or "No plugin output available."),
            "last_run": last_run if isinstance(last_run, str) else None,
            "maintenance": str(check.get("maintenance", "")).lower() == "true",
            "metrics_url": metrics_url(index) if safe_index and metrics_url else None,
        })
    result["total"] = sum(result["counts"].values())
    result["issue_count"] = len(result["issues"])
    result["last_check"] = max(dates) if dates else None
    result["issues"].sort(key=lambda c: (PRIORITY[c["state"]], c["name"].casefold(), c["index"]))
    if not result["total"]:
        result.update(state="empty", headline="WAITING FOR CHECK RESULTS",
                      message="No checks have been reported yet.")
    elif result["issue_count"]:
        state = next(s for s in ("critical", "warning", "unknown") if result["counts"][s])
        count = result["issue_count"]
        result.update(state=state,
                      headline=f"{count} CHECK{'S' if count != 1 else ''} NEED{'S' if count == 1 else ''} ATTENTION",
                      message="Open a check to inspect its metrics and history.")
    else:
        result.update(state="healthy", headline="ALL SERVICES ARE FINE",
                      message="Every reported check is returning OK.")
    if result["total"]:
        result["ok_percentage"] = round(result["counts"]["ok"] / result["total"] * 100)
    return result


def _services():
    """Actual process state works in containers as well as systemd installations."""
    agents = []
    inspected = True
    try:
        for process in psutil.process_iter(["pid", "name", "status"]):
            try:
                info = process.info
                if info.get("name") == "almond" and info.get("status") != psutil.STATUS_ZOMBIE:
                    agents.append(info["pid"])
            except (psutil.NoSuchProcess, psutil.AccessDenied):
                continue
    except (OSError, psutil.Error):
        inspected = False
    return [
        {"id": "almond", "name": "Almond agent",
         "state": "running" if agents else ("stopped" if inspected else "unknown"),
         "label": "Running" if agents else ("Not detected" if inspected else "Unavailable"),
         "detail": "PID " + ", ".join(str(pid) for pid in sorted(agents)) if agents else "Process state on this node"},
        {"id": "howru", "name": "HowRU web application", "state": "running",
         "label": "Running", "detail": "Serving this dashboard · PID " + str(os.getpid())},
    ]


def get_admin_overview_snapshot():
    # Import lazily so registering the blueprint cannot introduce a circular import.
    from api import admin_page as admin
    environment = admin.get_sys_info()
    data = None
    modified = None
    try:
        with Path(admin.jasonFile).open("r", encoding="utf-8") as source:
            # Use the open file's timestamp, including when the writer uses rename().
            modified = _iso(os.fstat(source.fileno()).st_mtime)
            data = json.load(source)
    except (OSError, ValueError, UnicodeError):
        pass
    snapshot = summarize(data, environment.get("node") or "This node",
                         lambda name: url_for("admin_page.view_metrics", file_name=name, page="metrics"))
    snapshot.update(environment=environment, services=_services(),
                    data_modified_at=modified, generated_at=_iso(time.time()),
                    booted_at=_iso(psutil.boot_time()))
    return snapshot


def register_admin_overview(blueprint):
    @blueprint.context_processor
    def overview_template_context():
        # The function is evaluated only by admin.html, not every admin template.
        return {"admin_overview_snapshot": get_admin_overview_snapshot}

    @blueprint.route("/almond/admin/overview-data", methods=["GET"])
    def overview_data():
        from api import admin_page as admin
        if not admin.is_logged_in():
            response = jsonify(error="Login required")
            response.status_code = 401
        else:
            # A different Gunicorn worker may receive the first poll. Initialize
            # its paths using the same configuration loading as the admin index.
            admin.load_conf(True)
            admin.read_conf()
            if not admin.enable_gui:
                response = jsonify(error="Administration is disabled")
                response.status_code = 403
            else:
                response = jsonify(get_admin_overview_snapshot())
        response.headers["Cache-Control"] = "no-store, private"
        response.headers["Vary"] = "Cookie"
        return response
