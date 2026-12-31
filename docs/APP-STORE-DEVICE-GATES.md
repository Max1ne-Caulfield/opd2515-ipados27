# Official App Store installation — evidence gate

Checked 2026-12-31 (UTC). This is a normal authorized-flow checklist, not an implementation of IPA decryption, re-signing, DRM removal or device-authentication bypass. Those mechanisms and their source trees are outside this change. No account was logged in, altered or transmitted by this audit.

## Current conclusion

**Not demonstrated on OPD2515.** Neither a successful host video/GPU regression nor an upstream screenshot proves Apple Account login, App Store download, installation or launch. There is no new device result or flashable release for this fork.

The inherited README is inconsistent: its Chinese status table says the current sign-in build fails before a two-factor challenge, while its English issue list says the challenge is displayed and final verification is under test. These are unverified upstream statements, not a successful sign-in receipt. Keep the actual device result unknown until dated evidence resolves the conflict.

## What the official material establishes

- Apple describes opening App Store, selecting **Get** or a price, and completing the offered confirmation. An Apple Account password may be requested. Biometric authentication is not asserted to be mandatory for every download.
- A valid payment method **may** be required even for a free app; this is not an unconditional requirement for every account. Billing/verification problems and some regional age requirements can block downloads.
- If installation restrictions hide App Store, Apple's guide describes allowing Installing Apps. The state and rendering of that setting on this port have not been verified.
- These retail support pages describe iPhone/iPad operation. They do **not** certify a third-party hardware port, specify a path for making Apple accept it, or establish its ability to run encrypted IPAs.

## Evidence still required

| Gate | Observable result | Status |
|---|---|---|
| Target build | Authorized matching SDK; full affected translation units compile/link; existing object/layout gates pass | Not run |
| Device baseline | Dated boot result, source revision and image hash on the actual tablet | Not run for this candidate |
| Settings | Relevant installation restrictions page renders and accurately reports the installation setting | Unknown |
| Account | Official UI reaches an authenticated account state without alternative authorization mechanisms | Unknown; inherited statements conflict |
| Account conditions | Region/age, billing and confirmation prompts satisfied where required | Unknown |
| Store browsing | Official Store loads and can search; stage-specific errors recorded | Not run |
| Free-app lifecycle | Authorized Get → confirmation → download → install → first launch; app/version/OS build recorded | Not run |
| Ordinary app I/O | Audio, input, video and display observations against the baseline | Host fixtures only; device pending |

Do not put account identifiers, passwords, cookies, tokens, receipts or device identifiers in a public bug report. Keep only redacted error codes, stage, app/version and build metadata. Any future account operation or purchase requires the user's specific authorization; this document does not authorize one.

## Primary sources

Retrieved directly with HTTP 200 and cross-checked on 2026-12-31 at 11:55 UTC:

1. Apple, **Download apps on your iPhone or iPad**: https://support.apple.com/en-us/102590
2. Apple, **If you can't download or update apps on your iPhone or iPad**: https://support.apple.com/en-us/102632

No inference about FairPlay internals or cryptographic protections is based on these pages. No protected installation path was examined or changed.
