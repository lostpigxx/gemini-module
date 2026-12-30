# Internal acceptance package

Use an isolated test environment. No module has production approval. See README.md for the packaged module's
commands and configuration. The exact library, version, platform, Git commit, build tools, RDB formats and direct
ELF dependencies are in manifest.json. The support matrix below takes precedence over general README guidance.

| Scope | Acceptance target | Current evidence from packaging |
| --- | --- | --- |
| Server | Valkey 9.1.5 on the named native Linux architecture | Single-module startup and identity |
| Runtime | RESP2 and RESP3, one build per deployment | Command compatibility pending |
| Topology | Standalone, primary/replica, three-primary Cluster with three replicas | Recovery and failover pending |
| Persistence | RDB, AOF and DUMP/RESTORE | Runtime format numbers only |

## Install and check

1. Compare the archive SHA256 with the independent validation log. Verify the archive and the matching report
   with the repository's ci/module_package.py before unpacking into a new directory.
2. Check the architecture and direct dependencies in manifest.json. Install compatible system libraries.
   Require matching libc and C++ ABI support. Recheck the library SHA256 after copying it.
3. Start a fresh Valkey 9.1.5 instance with `--loadmodule /absolute/path/to/the/library.so`. Use MODULE LIST and
   the module's INFO section to compare its name, version, commit and formats. Stop on any discrepancy.

## Upgrade and rollback rehearsal

Quiesce writes. Save the old executable, module, configuration, RDB, entire AOF directory and checksums together.
Restore an isolated copy with the old stack first. Test the new stack on another copy, verify application reads and
writes, persist and restart. Verify replication and slot ownership for distributed deployments. If a check fails,
stop the new stack and restore the verified old stack and matching backup into a clean directory. Check the data
and topology before resuming writes. Reconcile any post-backup writes separately.

## Known limitations

Historical snapshots, downgrades, mixed builds, rolling upgrades and cross-architecture restores have no
compatibility guarantee. Never open newly written state with an older module without a tested recovery plan.
Asynchronous replication can lose acknowledged changes on failover. This package gives no durability or
capacity guarantees. The release-readiness tracker records outstanding module-specific issues.
