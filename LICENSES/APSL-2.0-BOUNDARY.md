# APSL-2.0 Patch Boundary (`xnu-patches/`)

This repository **does NOT redistribute Apple XNU source files**.

- The `xnu-patches/` directory contains **unified patch files (`.patch`)** authored for the Lenovo Legion Y700 Gen 4 (TB322FC / SM8750P) bring-up, plus the `MIT` notice (`elden-24b156-usb-console.LICENSE.m1n1`) for the m1n1-derived DWC3 USB console code.
- Any original patch code written by UniXNU / Elden contributors is contributed under `BSD-2-Clause-Patent` (or `MIT` where marked).
- When a user applies these patches locally to their own checkout of Apple's open-source XNU tree (`xnu-12377`), the resulting combined derivative XNU source tree is governed by the **Apple Public Source License, Version 2.0 (APSL-2.0)** as published by Apple Inc. at <https://opensource.apple.com/license/apsl>.
- Do not commit patched Apple XNU source files or compiled Apple kernelcaches into this repository.
