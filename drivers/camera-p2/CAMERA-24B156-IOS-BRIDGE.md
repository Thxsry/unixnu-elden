# iPadOS 27.2.1 (`24B156`) Camera Integration Audit (`CoreMediaIO` / `CMIOExtension` / `cameracaptured` / `AVFoundation`)

Evidence-backed binary, plist, SDK TBD, and donor kernelcache audit performed strictly read-only against:
- Extracted 24B156 OS root: `/private/tmp/elden-os.yPRm`
- Donor 24B156 kernelcache (`iPad17,1..4`, J817/J818/J820/J821): `$ELDEN_IPSW_DIR/decompressed/kernelcache.im4p.decompressed` + `/private/tmp/prelinkinfo24b156.plist`
- Matching Xcode `iPhoneOS27.2.sdk` TBDs & headers (`CoreMediaIO.tbd`, `AVCaptureDevice.h`)

---

## 1. Executive Verdict

1. **`mediaserverd` is retired for camera capture on iPadOS 27.2.1 (`24B156`).** Capture services are now hosted by `/usr/libexec/cameracaptured` (`com.apple.cameracaptured`, enabled via `/System/Library/FeatureFlags/Domain/CameraCapture.plist` → `cameracaptured = FeatureComplete`), while playback and audio live in `mediaplaybackd` and `audiomxd`.
2. **Native `CoreMediaIO` `CMIOExtension` IS natively supported and actively used on iPadOS 27.2.1 (`24B156`) with ZERO Apple binary patching.**
   - `cameracaptured` directly publishes the XPC launch-event stream **`com.apple.cmio.registerassistantservice.system-extensions.matching`**.
   - `iPhoneOS27.2.sdk/System/Library/Frameworks/CoreMediaIO.framework/CoreMediaIO.tbd` exports the complete `CMIOExtension` Objective-C class hierarchy for `arm64e-ios` (`CMIOExtensionProvider`, `CMIOExtensionDevice`, `CMIOExtensionStream`, `CMIOExtensionStreamFormat`, `CMIOExtensionProviderProperties`, `CMIOExtensionDeviceProperties`, `CMIOExtensionStreamProperties`, `CMIOExtensionClient`, `CMIOExtensionSession`, `CMIOExtensionDiscoverySession`, `CMIOExtensionProxy`).
   - Two stock first-party LaunchDaemons already ship on `24B156` using this exact LaunchDaemon + `CMIOExtensionProvider` contract: `/usr/libexec/UVCAssistant` (`com.apple.cmio.uvcassistantextension`) and `/usr/libexec/ContinuityCaptureAgent` (`com.apple.cmio.ContinuityCaptureAgent`).
3. **Important Discovery Scope Nuance (`AVCaptureDeviceTypeExternal` vs `BuiltIn`):**
   - A zero-patch LaunchDaemon `CMIOExtensionProvider` (modeled 1:1 on `UVCAssistant`) exposes Rear + Front TB322FC cameras as `CMIOExtensionDevice`s discovered via `AVCaptureDeviceTypeExternal` and `AVCaptureDevice.systemPreferredCamera`. FaceTime (`avconferenced`), Safari/WebRTC, Zoom/Teams, and third-party iPadOS apps supporting iPadOS 17+ external cameras can stream directly with **zero Apple binary patching**.
   - Stock **`Camera.app` (`com.apple.camera`)** targets built-in wide cameras (`AVCaptureDeviceTypeBuiltInWideAngleCamera`) backed by `cameracaptured` → `AppleH16CamIn` / `H16ISP` / `appleh16camerad`. Emulating `AppleH16CamIn` + RTKit/Exclave ISP firmware is infeasible (`1,722` kernelcache symbol references, `RTBuddyService role=ISP`, `AppleExclaveCameraProxy`, `H16ISPServices`). Supporting stock `Camera.app` specifically (beyond FaceTime / WebRTC / third-party `AVFoundation` apps) would require investigating `CMIOExtensionPropertyDeviceSpecialDeviceType` or `com.apple.coremedia.figvirtualcapturecard.xpc` in Phase 3.

---

## 2. Exact Daemon Topology, Mach Services & LaunchEvents on `24B156`

### 2.1 `com.apple.cameracaptured` (`/usr/libexec/cameracaptured`)

- **Plist:** `/private/tmp/elden-os.yPRm/System/Library/LaunchDaemons/com.apple.cameracaptured.plist`
- **Feature Flag:** `/private/tmp/elden-os.yPRm/System/Library/FeatureFlags/Domain/CameraCapture.plist` → `cameracaptured.DevelopmentPhase = "FeatureComplete"` (`KeepAlive = true`, `UserName = mobile`, `ProcessType = Interactive`, `_Conclave = com.apple.cameracaptured.conclave`)
- **Linked Frameworks (`otool -L`):** `CMCapture.framework` (`CameraCapture-764.42.8`), `CMCaptureCore.framework`, `CoreMedia.framework`, `MediaSafetyNet.framework`, `Foundation.framework`
- **Imported Server Entry Points (`nm -u`):**
  - `_FigCaptureSourceServerStart`
  - `_FigCaptureSessionServerStart`
  - `_FigCameraViewfinderServerStart`
  - `_FigVirtualCaptureCardServerStartNew`
  - `_FigFlashlightServerStart`
  - `_FigCaptureDeferredContainerManagerServerStart`
  - `_FigExternalStorageDeviceManagerServerStart`
  - `_FigSandboxRegistrationServerStart`
- **Exact Mach Services (`MachServices`):**
  1. `com.apple.coremedia.capturesource`
  2. `com.apple.coremedia.capturesession`
  3. `com.apple.coremedia.cameraviewfinder`
  4. `com.apple.coremedia.figvirtualcapturecard.xpc`
  5. `com.apple.coremedia.flashlight`
  6. `com.apple.coremedia.capture.deferred.containermanager.xpc`
  7. `com.apple.coremedia.externalstoragedevicemanager.xpc`
  8. `com.apple.coremedia.sandboxserver.xpc`
  9. `com.apple.mediasafetynet.exceptions.cam`
- **Exact XPC Event Stream Published (`PublishesEvents`):**
  - **`com.apple.cmio.registerassistantservice.system-extensions.matching`**

### 2.2 First-Party `CMIOExtension` LaunchDaemon Blueprints on `24B156`

| Daemon | Plist | Binary | MachService | `LaunchEvents` Subscription | Embedded `__TEXT,__info_plist` Key |
|---|---|---|---|---|---|
| **UVCAssistant** | `com.apple.cmio.uvcassistantextension.plist` | `/usr/libexec/UVCAssistant` | `com.apple.cmio.uvcassistantextension` | `com.apple.cmio.registerassistantservice.system-extensions.matching` → `CMIOExtensionBundleIdentifier = com.apple.cmio.uvcassistantextension` | `CMIOExtension.CMIOExtensionMachServiceName = com.apple.cmio.uvcassistantextension` |
| **ContinuityCaptureAgent** | `com.apple.cmio.ContinuityCaptureAgent.plist` | `/usr/libexec/ContinuityCaptureAgent server` | `com.apple.cmio.ContinuityCaptureAgent` | `com.apple.cmio.registerassistantservice.system-extensions.matching` → `CMIOExtensionBundleIdentifier = com.apple.cmio.ContinuityCaptureAgent` | `CMIOExtension.CMIOExtensionMachServiceName = com.apple.cmio.ContinuityCaptureAgent` |

Note on `CoreMediaIO.framework/Localizable.loctable`:
- `SYSEXT_INVALID_DICTIONARY`: requires non-empty `CMIOExtension` dictionary in `Info.plist` (`__TEXT,__info_plist` for standalone LaunchDaemon executables).
- `SYSEXT_INVALID_MACH_SERVICE_NAME`: for third-party system extensions, `CMIOExtensionMachServiceName` must match an App Group prefix; for platform LaunchDaemons (`UVCAssistant` / `ContinuityCaptureAgent`), `com.apple.private.cmio.extension.configuration = true` authorizes direct Mach service registration under `com.apple.cmio.*`.

### 2.3 Built-In Apple Silicon ISP Daemons (`appleh16camerad`, `cameraispd`, `avconferenced`)

| Daemon | Plist | Trigger | MachService | Key IOKit UserClients (`codesign --entitlements`) |
|---|---|---|---|---|
| `appleh16camerad` | `com.apple.appleh16camerad.plist` | `IOResources` property `appleh16camerad = true` | `com.apple.appleh16camerad` | `AppleH16CamInUserClient`, `AppleH16PhotonDetectorUserClient`, `IOSurfaceRootUserClient`, `AGXDeviceUserClient`, `H11ANEInDirectPathClient` |
| `cameraispd` | `com.apple.cameraispd.plist` | `IOResources` property `cameraispd = true` | `com.apple.cameraispd` | `AppleCameraUserClient`, `AppleCameraPhotonDetectorUserClient`, `IOSurfaceRootUserClient`, `AGXDeviceUserClient` |
| `dietappleh16camerad` | `com.apple.dietappleh16camerad.plist` | `IOResources` property `dietappleh16camerad = true` | `com.apple.dietappleh16camerad` | Reduced-footprint bring-up/diagnostic ISP daemon |
| `avconferenced` | `com.apple.avconferenced.plist` | On-demand (`AVConference/UseAvconferenced`) | `com.apple.videoconference.camera`, `com.apple.videoconference.avconference` | Entitlements include `com.apple.camera.iokit-user-access`, `com.apple.private.avfoundation.capture.hidden-cameras.allow`, `com.apple.private.avfoundation.capture.nonstandard-client.allow` |

### 2.4 Key Codesign Entitlements Verified via `codesign -d --entitlements -`

- **`/usr/libexec/UVCAssistant` (minimal blueprint for a LaunchDaemon `CMIOExtensionProvider`):**
  - `com.apple.private.cmio.extension.configuration` = `true`
  - `com.apple.private.tcc.manager.check-by-audit-token` = `["kTCCServiceCamera"]`
  - `com.apple.security.exception.iokit-user-client-class` = `["IOSurfaceRootUserClient", "RootDomainUserClient", ...]` (replace USB classes with `"EldenCameraUserClient"` for TB322FC!)
- **`/usr/libexec/cameracaptured`:**
  - `application-identifier` = `"com.apple.cameracaptured"`, `platform-application` = `true`
  - `com.apple.camera.iokit-user-access` = `true`
  - `com.apple.private.IOSurface.wiredSendRights` = `true`
  - `com.apple.security.exception.iokit-user-client-class` = `[AppleH9CamInUserClient, AppleH10CamInUserClient, AppleH13CamInUserClient, AppleH16CamInUserClient, AppleCameraUserClient, AGXDeviceUserClient, AppleAVDUserClient, AppleAVE2UserClient, H11ANEInDirectPathClient, ...]`

---

## 3. Donor `24B156` Kernelcache Camera/ISP Kext Audit

Inspection of `/private/tmp/prelinkinfo24b156.plist` (327 prelinked kexts) and `kernelcache.im4p.decompressed` confirms:

| Prelink Bundle ID | `IOClass` / `IOUserClientClass` | Provider / Match | Kernelcache Refs |
|---|---|---|---|
| `com.apple.driver.AppleH16CameraInterface` | `AppleH16CamIn`, `AppleExclaveCameraProxy` (`AppleH16CamInUserClient`) | `RTBuddyService` (`role = ISP`), `AppleARMIODevice` (`isp,isp-generic-1`) | `AppleH16CamIn`: 1,722; `AppleH16CamInUserClient`: 13; `H16ISP`: 104 |
| `com.apple.driver.AppleH10PearlCameraInterface` | Pearl / TrueDepth camera interface | Embedded Apple ISP | — |
| `com.apple.driver.AppleH16PhotonDetector` | `AppleH16PhotonDetector` | `AppleARMIODevice` (`aop,h16,vd5b704`) | — |
| `com.apple.iokit.IOStreamFamily` | `IOStream` | Generic kernel streaming family | Present |
| `com.apple.driver.AppleM2ScalerCSCDriver` | `AppleM2ScalerCSCDriver` | `AppleARMIODevice` (`scaler,s5l8960x`) | Present |

**Architectural Takeaway:** Apple's built-in ISP stack on `24B156` is tightly coupled to RTKit (`RTBuddyService role=ISP`), Exclaves (`AppleExclaveCameraProxy` + `AppleCameraISPExclaveKitServices.framework`), and per-board tuning plists (`CMCapture.framework/J817/{BackWide,Front}-{IQTuning,ModuleConfig}.plist`). Attempting to spoof `AppleH16CamInUserClient` + `H16ISP` IPC is brittle and unnecessary.

---

## 4. Recommended Phase 3 End-to-End Bridge Architecture (Zero Apple Binary Patching)

```text
[TB322FC Hardware: S5KJNS @ CSIPHY3 + GC08A8 @ CSIPHY4 -> CSID0/1 -> VFE0/1 RDI0]
                                       |
                                       v
  Kernel XNU/IOKit Driver (EldenCameraService : IOService + EldenCameraUserClient)
    - Reuses Phase 1 (WL2868C + CCI0/1 + Sensor power) & Phase 2 (Modes + CSIPHY + CSID/IFE RDI)
    - Allocates 4-slot physically-contiguous 256 B aligned DMA ring via IOBufferMemoryDescriptor
    - Maps ring read-only into userspace via clientMemoryForType(); notifies frame-ready via
      IOUserClient async mach_port / OSAsyncReference64 (zero-copy raw BAYER10 delivery)
    - Exposes external methods: OPEN_SENSOR, SET_MODE, STREAM_ON/OFF, SET_EXPOSURE_GAIN, REQUEUE_BUF
                                       |
                                       v
  Userspace LaunchDaemon: /usr/libexec/EldenCamAssistant
    - LaunchDaemon plist: /System/Library/LaunchDaemons/com.apple.cmio.eldencamassistant.plist
      * MachServices: { "com.apple.cmio.eldencamassistant": true }
      * LaunchEvents: { "com.apple.cmio.registerassistantservice.system-extensions.matching": {
            "com.apple.cmio.eldencamassistant": {
              "CMIOExtensionBundleIdentifier": "com.apple.cmio.eldencamassistant"
            }
          }
        }
    - Embedded __TEXT,__info_plist:
      * CMIOExtension.CMIOExtensionMachServiceName = "com.apple.cmio.eldencamassistant"
    - Entitlements:
      * com.apple.private.cmio.extension.configuration = true
      * com.apple.private.tcc.manager.check-by-audit-token = ["kTCCServiceCamera"]
      * com.apple.security.exception.iokit-user-client-class = [
            "EldenCameraUserClient", "IOSurfaceRootUserClient", "AGXDeviceUserClient"
        ]
    - Links: CoreMediaIO.framework, CoreMedia.framework, CoreVideo.framework, IOSurface.framework,
             IOKit.framework, Metal.framework (or CPU NEON fallback from Phase 2 RAW10->NV12)
    - Publishes TWO CMIOExtensionDevice objects under one CMIOExtensionProvider:
      1. "TB322FC Rear Camera (S5KJNS)"  — 4080x3072 / 1920x1080 @ 30 fps, rotated 90° CW -> NV12 (420f)
      2. "TB322FC Front Camera (GC08A8)" — 3264x2448 / 1632x1224 @ 30 fps, rotated 270° CW -> NV12 (420f)
    - Runs lightweight userspace ISP (black-level 64, bilinear/Malvar-He-Cutler debayer,
      grey-world AWB, simple AE feeding SET_EXPOSURE_GAIN back to kernel, sRGB gamma, rotation)
      directly into CVPixelBuffer / IOSurface (kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
      wrapped as CMSampleBuffer -> -[CMIOExtensionStream sendSampleBuffer:discontinuity:hostTimeInNanoseconds:]
                                       |
                                       v
  Stock 24B156 cameracaptured -> AVFoundation / FaceTime / Safari WebRTC / Third-Party Apps
    (Zero patches to Apple binaries, frameworks, or kernelcache!)
```

### Phase 3 Follow-Up Checkpoints
1. **Verify `CMIOExtensionPropertyDeviceSpecialDeviceType` & `CMIOExtensionPropertyDeviceTransportType`:** Test on live `24B156` whether setting `kIOAudioDeviceTransportTypeBuiltIn` (`'bltn'`) and/or `CMIOExtensionPropertyDeviceSpecialDeviceType` lets stock `Camera.app` enumerate the extension, or whether stock `Camera.app` strictly filters out `CMIOExtension` sources (while FaceTime/Safari/third-party `AVCaptureDeviceDiscoverySession` work immediately).
2. **SMMU SID `0x1c00` Bypass / Identity Mapping:** Confirm whether Qualcomm SM8750 `apps_smmu` stream `0x1c00` is in bypass on boot or requires a minimal Stage-1 identity map in XNU before VFE-gen4 RDI0 DMA writes to physical memory.
3. **GT9764 Rear Autofocus VCM (`cci0_i2c0 @ 0x0c`, LDO5 `2.808 V`):** Wire as an optional `SET_LENS_POS` `IOUserClient` selector in Phase 3 once live preview frames are streaming.
