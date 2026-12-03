# Patches for tor on SerenityOS

## `0001-Tests-Use-the-portable-ifc_req-member-of-struct-ifco.patch`

Tests: Use the portable ifc_req member of struct ifconf

test_address.c sets the request buffer through glibc's ifc_ifcu.ifcu_req
union member. SerenityOS (like the BSDs) only provides the standard
ifc_req and ifc_buf names, so use ifc_req instead.

## `0002-Workqueue-Use-a-separate-condition-variable-for-thre.patch`

Workqueue: Use a separate condition variable for thread startup

The main thread waits for the worker threads to start by waiting on
pool->condition with pool->control_lock, while the worker threads wait on
the same condition variable with pool->lock. POSIX leaves concurrent waits
on one condition variable with different mutexes undefined, and
SerenityOS's LibC aborts on it. Give the startup handshake its own
condition variable.

