# Security Policy

This repository is the OpenIRL fork of [Haivision SRT](https://github.com/Haivision/srt).

## Reporting a vulnerability

Do not open a public issue for a security problem.

**SRTLA parts of this fork.** This covers `srtcore/srtla_rec.h`, `srtcore/srtla_rec.cpp`, the
`SRTO_SRTLA` option, `srt_srtla_stats()` and the SRTLA-only code paths in libsrt.
Report it through GitHub private vulnerability reporting on
[OpenIRL/srt](https://github.com/OpenIRL/srt/security/advisories/new).

**Everything else.** Problems that also exist in Haivision SRT belong to the upstream project:
[Haivision/srt](https://github.com/Haivision/srt). Contact Haivision privately as described there,
not through a public issue.

If you are not sure where a problem belongs, report it to OpenIRL/srt.

## Supported versions

Only the latest `v*+openirl.N` release receives security fixes.
