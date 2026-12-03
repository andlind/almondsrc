"""Read-only proxy metric resolution. This module has no session dependencies."""
import os

from flask import abort


def resolve_metric(directory, selection, current_file, host=None):
    """Resolve an exact or host-prefixed file strictly inside the metrics tree."""
    name = current_file if selection == 'Current metrics' else selection
    if not name or name in ('.', '..') or any(c in name for c in ('/', '\\', '\x00')):
        abort(400, description='Invalid metric filename')
    candidates = [name]
    if host:
        if any(c in host for c in ('/', '\\', '\x00')):
            abort(400, description='Invalid metric host')
        hostname = host.split('.')[0]
        if hostname and not name.startswith(hostname + '_'):
            candidates.append(hostname + '_' + name)

    base = os.path.realpath(directory)
    for candidate in candidates:
        path = os.path.realpath(os.path.join(base, candidate))
        if os.path.commonpath([base, path]) != base:
            continue
        if os.path.isfile(path):
            return candidate, path
    abort(404, description='Metric file not found')
