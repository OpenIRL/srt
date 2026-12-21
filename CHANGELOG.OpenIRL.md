# Changelog (OpenIRL fork)

Changes of the OpenIRL fork on top of Haivision SRT.
Upstream changes are listed in the [Haivision SRT releases](https://github.com/Haivision/srt/releases).

The format follows Keep a Changelog 1.1.0.
Versions are named `v<upstream version>+openirl.<N>`.

## [Unreleased]

### Security

- SRTLA: a group is bound to its connection only once the connection is accepted. Before, a
  handshake rejected after the listen callback left its group bound to a socket that never
  existed, and the group kept its slot until restart; 200 such attempts made every new sender get
  `REG_ERR`.
- SRTLA: a group that carries no connection for 30 s is removed even while its links send
  keepalives, and one source (IPv4 address, IPv6 /64) keeps at most four such groups. Before,
  keepalives alone could hold all 200 group slots. A full group table is logged as a warning.
- SRTLA: the published link `connectionId` is a keyed hash (SipHash-2-4, key drawn per listener).
  Before, it was an unkeyed FNV-1a hash of address and port, so a guessed sender address could be
  confirmed against it.
- SRTLA: `SRTO_SRTLA` can be set only before `srt_bind()`, as documented, and the peer address
  check is relaxed only on a listener that has the SRTLA demux.

### Fixed

- SRTLA: the sequence window is cleared by range. A sender jumping its sequence numbers cost the
  shared receive worker up to 65,535 steps per packet.

### Changed

- `LICENSING.md` names the copyright holder of the SRTLA receiver and its license for OpenIRL Relay.

## [v1.5.7+openirl.0] - 2026-12-05

Based on Haivision SRT 1.5.7 (previously 1.5.4).

### Security

- SRTLA: packets from a link reach only the listener (handshakes) or the connection bound to the
  link's own group. Before, a registered link could address any SRTLA connection on the listener
  by its socket ID. See
  [GHSA-jvgw-374w-5jjw](https://github.com/OpenIRL/srt/security/advisories/GHSA-jvgw-374w-5jjw).

### Changed

- SRTLA: a silent link stays registered for 10 s, and recovery keepalives go out every second.
- The SRTLA receiver builds with C++03 like the rest of libsrt.

### Fixed

- SRTLA: SRT extended control packets (key material refresh) are passed to the connection, so
  encrypted streams survive a key refresh.
- SRTLA: keepalives shorter than the SRT header are answered.
- SRTLA: the ack log of a new link starts zeroed.

## [v1.5.4+openirl.4] - 2026-10-11

### Fixed

- SRTLA: the connection survives when all links drop out for a few seconds at once.
- SRTLA: per-link statistics are correct again after the sender reconnects.

## [v1.5.4+openirl.3] - 2026-09-10

### Added

- `SRT_TRACEBSTATS`: `pktRcvLossConfirmed`, `pktRcvLossConfirmedTotal`, `pctSndQuality` and
  `pctRcvQuality`.
- SRTLA end-to-end test harness in `testing/srtla-e2e` and the `srtla-e2e` workflow.

### Changed

- SRTLA: better recovery of lost packets on lossy bonded links.
- SRTLA: connections have a minimum receiver latency of 1000 ms. A lower setting is raised on
  accept and logged.

### Fixed

- SRTLA: lost packets that could not be recovered no longer cause repeated requests to the sender.
- SRTLA: per-link transit and jitter statistics are no longer distorted under heavy loss.

## [v1.5.4+openirl.2] - 2026-07-07

### Added

- SRTLA receiver inside libsrt. A listener with `SRTO_SRTLA` accepts SRTLA senders directly,
  without a separate `srtla_rec` process.
- `LICENSE.AGPL` and `LICENSING.md`. The SRTLA receiver files are AGPL-3.0-only; all other files
  stay MPL-2.0.
- Workflow `upstream-sync.yml` that opens an issue when a new stable Haivision SRT release
  appears, and `scripts/upstream-merge.sh` to merge it.

### Changed

- **Breaking:** `SRTO_SRTLAPATCHES` is renamed to `SRTO_SRTLA` (same value, 120).
- **Breaking:** `SRT_SRTLA_STATS` and `SRT_SRTLA_PEER_STATS` have new fields (`version` 2).
  The values are computed by libsrt.

### Removed

- Statistics received from an external `srtla_rec`.

## [v1.5.4+openirl.1] - 2026-06-29

### Added

- Socket option `SRTO_SRTLAPATCHES` (120). It enables receiver changes for bonded links.
- `srt_srtla_stats()` with `SRT_SRTLA_STATS`: per-link statistics received from an external
  `srtla_rec`.

### Changed

- With `SRTO_SRTLAPATCHES`, fewer needless retransmissions over bonded links.

[Unreleased]: https://github.com/OpenIRL/srt/compare/v1.5.7%2Bopenirl.0...HEAD
[v1.5.7+openirl.0]: https://github.com/OpenIRL/srt/compare/v1.5.4%2Bopenirl.4...v1.5.7%2Bopenirl.0
[v1.5.4+openirl.4]: https://github.com/OpenIRL/srt/compare/v1.5.4%2Bopenirl.3...v1.5.4%2Bopenirl.4
[v1.5.4+openirl.3]: https://github.com/OpenIRL/srt/compare/v1.5.4%2Bopenirl.2...v1.5.4%2Bopenirl.3
[v1.5.4+openirl.2]: https://github.com/OpenIRL/srt/compare/v1.5.4%2Bopenirl.1...v1.5.4%2Bopenirl.2
[v1.5.4+openirl.1]: https://github.com/OpenIRL/srt/compare/v1.5.4...v1.5.4%2Bopenirl.1
