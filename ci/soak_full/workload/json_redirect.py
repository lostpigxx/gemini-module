"""Validate a single rejected JSON.GET during an observed shard outage."""

import json

from ..shadow.model import digest_obj
from .json_wl import _check_document
from .redirect import verify_redirect as verify_pair


class VerifiedJSONRedirect(Exception):
    """Discard the stale route and count a failed read, never a successful operation."""


def _read_document(client, rec, state):
    if rec.module not in ("json", "json_idx") or not rec.digest:
        raise AssertionError("JSON redirect lacks an expected document")
    raw = client.execute_command("JSON.GET", rec.key, "$")
    if raw is None:
        raise AssertionError(f"JSON redirect missing {rec.key} on {state['port']}")
    doc, = json.loads(raw)
    state.update(version=doc.get("_v"), digest=digest_obj(doc))
    _check_document(rec.key, doc, rec)


def verify_redirect(request, error):
    verify_pair(request, error, _read_document, command="JSON.GET")
