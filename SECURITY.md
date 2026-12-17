# Security

## Reporting a vulnerability

Please do not open a public issue for a security problem.

Write to **hello@yngest.com** with "Security" in the subject. Tell us what you found, which version of the module and of Zephyr, which board, and how to reproduce it. A proof of concept helps but is not required.

What happens next:

- We confirm that we received your report.
- We tell you what we found and what we plan to do. Fixes for the device SDK go into a new release of this module, with a note in the [changelog](CHANGELOG.md).
- We credit you in the release notes, unless you prefer not to be named.

## Supported versions

The module is in alpha. Only the latest release gets security fixes.

| Version | Security fixes |
|---|---|
| 0.1.x | yes |

## What counts

Anything that lets someone read or change a device's key, certificate, twin or readings without permission, make a device trust a server it should not trust, or enrol a device without a valid claim code. Problems in Zephyr, MCUboot, Mbed TLS or TF-M themselves go to their projects.
