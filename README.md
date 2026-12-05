# omarchy-session-launch

Fast C/libsystemd Wayland session launcher for Omarchy.

Replaces the multi-process Python `uwsm` login startup chain (`start`, `prepare-env`, `exec`, `waitenv`, and `drop-master`) with a single event-driven native binary talking directly to the user systemd manager over `sd-bus`.

Build with `make` (needs `systemd-libs` and a C compiler) and install with `make install` (installs to `/usr/bin/omarchy-session-launch`).
