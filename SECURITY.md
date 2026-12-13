# Security Policy

## Reporting a Vulnerability

Please report suspected security vulnerabilities in Open-IOV (`vgsp.ko`, userspace tools, or hypervisor interfaces) **privately** rather than opening a public GitHub issue:

- **GitHub Private Vulnerability Reporting**: Use the *Security -> Advisories -> Report a vulnerability* workflow on `https://github.com/arthurrasmusson/open-iov`.
- **Direct Email**: Send private reports to **arthur@vgpu.io** with reproduction steps or source-level details, affected commit/tag, and your preferred attribution for coordinated disclosure.

## Response & Disclosure

- We aim to acknowledge private reports within 48 hours and work with reporters on a fix and coordinated disclosure timeline before publishing details.
- Release builds of `vgsp.ko` must be compiled with the default `VGSP_DEBUG=0` and pass `make -C kernel elf-audit`.
