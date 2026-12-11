# Security policy

## Supported versions

Security fixes target the latest stable WSM release. Update before checking
whether an issue remains reproducible. Older versions do not have a separate
security maintenance branch. This policy does not imply a completed security
audit or guarantee that WSM or its bundled components are free of vulnerabilities.

## Report a vulnerability privately

Use [Report a vulnerability](https://github.com/awakcon1234/wsm/security/advisories/new)
in this repository's Security tab. Do not post exploit details or sensitive
information in public issues, pull requests or Discord messages.

Include the affected WSM version, Windows version, relevant configuration,
reproduction steps, expected security boundary, potential impact and a minimal
proof of concept where appropriate. Test only systems you own or have permission
to assess. Reports involving the daemon, local APIs, shared files, guest/host
integration, updates or packaged components are relevant.

Never upload passwords, access tokens, Apple Account credentials, private SSH
keys, full runtime disks or unrelated personal files. Review diagnostic reports
and screenshots before sharing; automatic redaction may not remove everything.

Ordinary setup failures, app compatibility problems and feature requests belong
in the public issue forms, with appropriate non-sensitive diagnostics. For an
upstream component vulnerability, identify the component so we can coordinate
with its maintainers rather than disclosing it publicly prematurely.

## Response and disclosure

We aim to acknowledge private reports within seven days. This is a best-effort
target, not a guaranteed service level or fix deadline. We will investigate,
communicate progress when possible and coordinate disclosure after assessing
the report. Please allow time for reproduction, a fix and verification.
