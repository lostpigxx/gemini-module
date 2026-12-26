"""Protocol & API Ergonomics Auditor for Multi-Module Valkey 9.1.5 Workflows.

Runs alongside real business code under both RESP2 (protocol=2) and RESP3 (protocol=3)
to surface reply-shape inconsistencies, type mismatches, error-code ambiguity, and
cross-module glue friction rather than hiding them behind silent fallbacks.
"""

from __future__ import annotations

import json
from dataclasses import asdict, dataclass, field
from typing import Any


def to_str(val: Any) -> str:
    if isinstance(val, bytes):
        return val.decode("utf-8", errors="replace")
    return str(val)


def normalize_map(raw: Any) -> dict[str, Any]:
    """Decode RESP3 dict or RESP2 flat [k, v, ...] list into a str-keyed dict."""
    if isinstance(raw, dict):
        return {to_str(k): v for k, v in raw.items()}
    if isinstance(raw, list) and len(raw) % 2 == 0:
        return {to_str(raw[i]): raw[i + 1] for i in range(0, len(raw), 2)}
    raise TypeError(f"Expected map (dict or even-length list), got {type(raw).__name__}: {raw!r}")


def sample_repr(val: Any, limit: int = 120) -> str:
    s = repr(val)
    return s if len(s) <= limit else s[: limit - 3] + "..."


@dataclass
class AuditFinding:
    finding_id: str
    severity: str  # P0, P1, P2
    category: str  # resp3_type, resp_shape, naming, edge_case, error_code, cross_module
    module: str
    command: str
    title: str
    details: str
    recommendation: str
    samples: dict[str, str] = field(default_factory=dict)


class ProtocolAuditor:
    """Collects deterministic protocol & API consistency findings across RESP2/RESP3 runs."""

    def __init__(self) -> None:
        self._findings: dict[str, AuditFinding] = {}
        self.checks_run: int = 0

    def record(
        self,
        finding_id: str,
        severity: str,
        category: str,
        module: str,
        command: str,
        title: str,
        details: str,
        recommendation: str,
        protocol: int | None = None,
        sample: Any = None,
    ) -> None:
        key = finding_id
        if key not in self._findings:
            self._findings[key] = AuditFinding(
                finding_id=finding_id,
                severity=severity,
                category=category,
                module=module,
                command=command,
                title=title,
                details=details,
                recommendation=recommendation,
            )
        if protocol is not None and sample is not None:
            self._findings[key].samples[f"resp{protocol}"] = sample_repr(sample)

    def check_map_reply(
        self,
        module: str,
        command: str,
        raw: Any,
        protocol: int,
        required_keys: list[str] | None = None,
    ) -> dict[str, Any]:
        self.checks_run += 1
        if protocol == 3 and not isinstance(raw, dict):
            self.record(
                finding_id=f"resp3-non-map:{module}:{command}",
                severity="P1",
                category="resp_shape",
                module=module,
                command=command,
                title=f"{command} does not return a RESP3 Map",
                details=f"Expected dict under RESP3, received {type(raw).__name__}.",
                recommendation="Use ValkeyModule_ReplyWithMap so RESP3 clients receive native maps.",
                protocol=protocol,
                sample=raw,
            )
        parsed = normalize_map(raw)
        if required_keys:
            missing = [k for k in required_keys if k not in parsed]
            if missing:
                self.record(
                    finding_id=f"missing-keys:{module}:{command}",
                    severity="P0",
                    category="resp_shape",
                    module=module,
                    command=command,
                    title=f"{command} missing expected fields: {missing}",
                    details=f"Got keys {sorted(parsed.keys())}, expected {required_keys}.",
                    recommendation="Align reply fields with documented contract.",
                    protocol=protocol,
                    sample=raw,
                )
        return parsed

    def check_bool_field(
        self,
        module: str,
        command: str,
        parsed: dict[str, Any],
        field_name: str,
        protocol: int,
    ) -> bool:
        self.checks_run += 1
        val = parsed.get(field_name)
        if protocol == 3 and not isinstance(val, bool):
            self.record(
                finding_id=f"resp3-bool-as-int:{module}:{command}:{field_name}",
                severity="P2",
                category="resp3_type",
                module=module,
                command=command,
                title=f"{command}.{field_name} returns {type(val).__name__} instead of RESP3 Boolean",
                details=(
                    f"Under RESP3, boolean-semantic field '{field_name}' returned {val!r} "
                    f"({type(val).__name__}) instead of RESP3 bool (ValkeyModule_ReplyWithBool)."
                ),
                recommendation=(
                    "Decide a repo-wide RESP3 policy: either consistently use ReplyWithBool for "
                    "boolean flags under RESP3 (or document int 0/1 across all modules)."
                ),
                protocol=protocol,
                sample=val,
            )
        return bool(val)

    def check_float_field(
        self,
        module: str,
        command: str,
        val: Any,
        field_name: str,
        protocol: int,
    ) -> float:
        self.checks_run += 1
        if protocol == 3 and not isinstance(val, float):
            self.record(
                finding_id=f"resp3-double-as-str:{module}:{command}:{field_name}",
                severity="P2",
                category="resp3_type",
                module=module,
                command=command,
                title=f"{command}.{field_name} returns {type(val).__name__} instead of RESP3 Double",
                details=(
                    f"Under RESP3, floating-point field '{field_name}' returned {val!r} "
                    f"({type(val).__name__}) instead of RESP3 double (ValkeyModule_ReplyWithDouble)."
                ),
                recommendation=(
                    "Use ValkeyModule_ReplyWithDouble under RESP3 (or document string-encoded doubles) "
                    "uniformly across search/graph/timeseries."
                ),
                protocol=protocol,
                sample=val,
            )
        return float(to_str(val))

    def check_error_code(
        self,
        module: str,
        command: str,
        exc: Exception,
        scenario: str,
        protocol: int,
    ) -> None:
        self.checks_run += 1
        msg = str(exc)
        prefix = msg.split(" ", 1)[0] if msg else ""
        if prefix == "ERR" or not prefix.isupper():
            self.record(
                finding_id=f"generic-err-code:{module}:{command}:{scenario}",
                severity="P2",
                category="error_code",
                module=module,
                command=command,
                title=f"{command} ({scenario}) returns generic 'ERR' prefix instead of typed error code",
                details=(
                    f"Received error {msg!r}. Callers cannot reliably distinguish retriable/expected "
                    f"domain errors from syntax errors without brittle substring matching "
                    f"(contrast with gemini-crdt's CRDTSTALE / CRDTKEY prefixes)."
                ),
                recommendation=(
                    "Consider typed domain error prefixes (e.g. RLDUPLICATE / QLEASEEXPIRED / "
                    "QNOTFOUND / GSUPERSEDED) or document canonical error strings."
                ),
                protocol=protocol,
                sample=msg,
            )

    @property
    def findings(self) -> list[AuditFinding]:
        order = {"P0": 0, "P1": 1, "P2": 2}
        return sorted(
            self._findings.values(),
            key=lambda f: (order.get(f.severity, 9), f.module, f.finding_id),
        )

    def to_dict(self) -> dict[str, Any]:
        return {
            "checks_run": self.checks_run,
            "total_findings": len(self._findings),
            "by_severity": {
                sev: sum(1 for f in self._findings.values() if f.severity == sev)
                for sev in ("P0", "P1", "P2")
            },
            "findings": [asdict(f) for f in self.findings],
        }

    def to_json(self) -> str:
        return json.dumps(self.to_dict(), indent=2, ensure_ascii=False)

    def print_report(self) -> None:
        items = self.findings
        print("\n" + "=" * 78)
        print(f"  Protocol & API Ergonomics Audit Summary ({self.checks_run} checks, {len(items)} findings)")
        print("=" * 78)
        if not items:
            print("  No protocol or ergonomics anomalies recorded.")
            return
        for idx, f in enumerate(items, 1):
            print(f"  [{idx:02d}] [{f.severity}] ({f.category}) {f.module} :: {f.command}")
            print(f"       Issue : {f.title}")
            print(f"       Detail: {f.details}")
            if f.samples:
                print(f"       Sample: {f.samples}")
            print(f"       Fix   : {f.recommendation}")
