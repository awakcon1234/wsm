# Getting help

Search [existing issues](https://github.com/awakcon1234/wsm/issues) first. Add details
to a matching report instead of opening duplicates. Use the setup, runtime/app
or feature-request form that fits the problem.

For informal questions, community help and testing feedback, join the
[WSM Discord server](https://discord.gg/xYSAg4SfAJ). Use GitHub issue forms for
reproducible bugs so diagnostics and investigation remain in one place. Report
security vulnerabilities through the private channel in SECURITY.md.

## Setup diagnostics

Record the WSM version, stage/percentage, elapsed time, Windows version, drive
type/free space and whether this is a fresh setup or a retry. Preserve evidence
before restarting or retrying where possible.

- Attach `<WSM root>/logs/provision.log`, or explain if it could not be obtained.
- A matching PPM is optional but **strongly recommended**: for example
  `logs/installer-error-screen.ppm`, `logs/last-installer-screen.ppm`,
  `logs/last-signin-screen.ppm` or `cache/tmp/prov_screen.ppm`, when present.
  Names vary by stage/build; use the screen from the failed attempt, not an
  unrelated older image. ZIP a PPM if GitHub does not accept its extension.
- An exported WSM diagnostic report and its accompanying screenshots also help.

## WSM or Mac app problems

Use WSM Settings → **Save diagnostic report** (or the diagnostic export offered
by setup). Attach the generated `WSM-diagnostics-*.txt` report and relevant
accompanying image files. The report is usually saved to the Windows Desktop;
follow the actual saved path shown by WSM. Include the app/version, exact
reproduction steps, expected/actual behavior and relevant scaling/device details.
If export does not work, state that and attach available relevant logs instead.

Review files before uploading. Do not post passwords, tokens, private SSH keys,
Apple Account information, full runtime disks or unrelated personal files.
Redaction is helpful but not a guarantee that every sensitive detail is removed.

For vulnerabilities use [private reporting](SECURITY.md). WSM is in active
development: reports need time to reproduce, investigate and test, and support
or compatibility cannot be guaranteed for every system or application.
