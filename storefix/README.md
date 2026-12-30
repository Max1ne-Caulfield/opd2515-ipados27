# OPD2515 store/auth 修复构建包

用途：在云端 macOS（Xcode 26.6 / iOS 27 SDK）上编译 4 个 4 KiB 页的 iOS 27 arm64/arm64e 组件：

- `libunixnu_apple_auth_store.dylib`（compat，含 GUID 对齐、`fpdec`/`installd` 同步解密钩子、iCloud/NAC 钩子）
- `unixnu-anisetted`（GSA/ADI/KBSYNC、FairPlay 解密、`fpdec` watcher）
- `unixnu-nacd`（NAC/Absinthe 签名、APNs 身份）
- `unixnu-sapd`（Mesal/absinthe 签名桥）

源码快照来自公开的实机验证分支：`JeremyGeeker/AppleAuthStore`，`opd2515-phase2 @ 808f30363e053c0cc85ffdbd89b9cb2bf82c053b`。该分支已包含 GUID 对齐（`store_align` / 12 位 `store_guid`）。

## 在云端 Mac 上构建

```bash
git clone --depth 1 -b fix/store-auth-runtime https://github.com/Max1ne-Caulfield/opd2515-ipados27.git
cd opd2515-ipados27/storefix
bash build-on-mac.sh
```

需要准备好 Xcode 26.6（含 iOS 27 SDK）、`cmake`、`ninja`、`git`、Python 3。脚本会在缺 `cmake`/`ninja` 且存在 Homebrew 时自动安装。

构建会联网下载 MbedTLS 3.6.2、apple-auth、iOSStore 固定提交和 Unicorn 2.1.1，耗时取决于网络和 CPU。

## 构建后加密回传（一条命令）

```bash
cd ~/opd2515-ipados27/storefix
bash return-encrypted.sh
```

脚本会把 `auth-stage.tar.gz`、校验文件、构建报告和构建日志再打成一个 `auth-return.tar.gz`，用一次性随机 48 位十六进制密码做 AES-256-CBC + PBKDF2-HMAC-SHA256（100000 次）加密，做本地解密往返校验，然后只上传密文 `auth-return.tar.gz.enc` 到 filebin，并在终端最后打印两行：

```text
URL=https://filebin.net/.../auth-return.tar.gz.enc
PASS=...
```

把这两行原样发回即可；**不要上传或发回明文归档**。如果云端机不能直连 filebin，请把 `auth-return.tar.gz.enc` 下载或另行上传，并把下载链接和 `PASS` 分开发回。

## 产出的文件

构建完成后目录下会有：

```text
runtime-stage/
  lib/libunixnu_apple_auth_store.dylib
  bin/unixnu-anisetted
  bin/unixnu-nacd
  bin/unixnu-sapd
  daemons/org.unixnu.anisetted.plist
  daemons/org.unixnu.nacd.plist
  daemons/org.unixnu.sapd.plist
  build-report.json
auth-build-report.json
auth-stage.tar.gz
auth-stage.tar.gz.sha256
```

执行上面的 `bash return-encrypted.sh` 后，只需把终端打印的 `URL=` 和 `PASS=` 两行发回；不需要另外发送明文文件。

参考的 4 KiB 预期 CDHash（与实机成功运行层一致时是 MATCH；若编译器版本不同可能有差异，以报告中的实际 CDHash 为准）：

- compat：`fe54468104a458ab8f7b1c8aa473553b16cda9fe`
- anisetted：`78b31e533da9ad363d1c99546a081592c30750c8`
- nacd：`36e715380f4f8fa121b479ac0f94e346a1519318`
- sapd：`5426e012a9973069df54d7146237cf4af3763d59`

如果构建失败，请把终端最后 80 行完整报错一起发回。
