# Security Policy

## Supported Versions

Security and memory-safety fixes are maintained for the latest `v1.0.x` release line on `main`.

| Version | Supported |
| ------- | --------- |
| `v1.0.x` | Yes |
| `< v1.0` | No |

## Reporting a Vulnerability

If you discover a memory-safety issue, crash, or network/USB protocol vulnerability in `stream-module/`, `stream-conf/`, `client/`, or the subsdks:

- Use GitHub's **Report a vulnerability** (Private Vulnerability Reporting) on this repository if enabled, or open a GitHub issue for non-sensitive crashes and bounds bugs.
- Include the affected component, OunceDVR version, platform, and minimal reproduction steps.

OunceDVR is strictly a local-network / USB-C screen and audio streaming tool for user-owned devices; ports `9090`–`9092` are intended for trusted local LAN use only.
