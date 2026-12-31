"""Verify a rejected CMS preflight. An increment with an unknown outcome is never eligible."""

from .redirect import verify_redirect


class VerifiedCMSPrecheck(Exception):
    """Discard a stale route, count the rejection and skip the entire increment."""


def _read_hot(client, rec, state):
    expected = rec.meta.get("hot")
    if rec.module != "cms" or type(expected) is not int or expected <= 0:
        raise AssertionError("CMS precheck lacks a known counter")
    reply = client.execute_command("CMS.QUERY", rec.key, "hot")
    state["reply"] = reply
    # A sketch can overestimate. Only an exact observation supports this narrow classification.
    if not isinstance(reply, list) or len(reply) != 1 or type(reply[0]) is not int or reply[0] != expected:
        raise AssertionError(f"CMS precheck on {rec.key} at {state['port']}: got {reply!r}, expected [{expected}]")
    state["hot"] = reply[0]


def verify_precheck(request, error):
    verify_redirect(request, error, _read_hot, command="EXISTS")
