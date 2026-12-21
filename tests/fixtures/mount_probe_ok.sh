#!/bin/sh
# Deterministic OK reply for unit tests: dev=424242, blocks=1000000,
# bfree=600000, bavail=400000, frsize=4096 (total 4,096,000,000 bytes).
printf 'OK 424242 1000000 600000 400000 4096\n'
