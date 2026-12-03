# BitNES

BitNES is an Android NES (Famicom) emulator. It is an independent **fork of
[NES.emu](https://github.com/Rakashazi/emu-ex-plus-alpha) by Robert Broglia**,
built on the Imagine platform library, the EmuFramework application framework,
and the FCEUX emulation core.

This repository contains the complete source code corresponding to the BitNES
app distributed on Google Play (package `app.bitnes.android`), as required by
its license.

- [日本語版は下部にあります](#bitnes日本語)

## License

BitNES is free and open-source software licensed under the **GNU General
Public License v3.0 (GPLv3)**. See `LICENSE` (also preserved as `COPYING.GPL`).

The FCEUX core is licensed under the GNU GPL (v2 or later). All upstream
copyright notices and license texts in this tree are preserved unchanged.

## Name and icon rights

The GPL above covers the source code only. The name **"BitNES"** and the
BitNES icon design (including the gold "BitNES Pro" variant) are the
branding of **KasuFugu Family**, the publisher of BitNES, and the rights to
them belong to KasuFugu Family. The GPL does not grant any right to use the
name or icon as your own branding: if you fork or redistribute this code,
you must change the name and icon to your own — just as BitNES itself
changed the name and icon from the upstream NES.emu. See
[`NOTICE.md`](NOTICE.md) for details.

## Credits

- **Robert Broglia** — author of NES.emu, the Imagine library, and
  EmuFramework. Upstream project: <https://github.com/Rakashazi/emu-ex-plus-alpha>
  / <https://www.explusalpha.com>
- **The FCEUX Team** — authors of the FCEUX emulation core. <https://fceux.com>

BitNES is not affiliated with, endorsed by, or connected to Nintendo.
NES and Famicom are trademarks of Nintendo.

## Changes from upstream NES.emu

The fork's changes are intentionally minimal:

1. **Name and package ID** — the app is named "BitNES"
   (`NES.emu/metadata/conf.mk`: `metadata_name = BitNES`,
   `metadata_id = app.bitnes.android`), so it can be installed alongside the
   original NES.emu. The in-app title bar shows "BitNES 1.0.0".
2. **Original icons** — the launcher icons, adaptive icon, TV banner, and
   OUYA icon in `NES.emu/res/icons/` were replaced with an original design
   (cream background, burgundy cross and circles). The master artwork and the
   generator scripts are in `manual-build/` (`icon-master-512.png`,
   `make_icons_v2.py`).
3. **Menu** — the "Online Documentation" item that linked to the upstream
   author's website was removed from the main menu
   (`EmuFramework/src/gui/MainMenuView.cc`).
4. **Build method** — the distributed binary was assembled with the
   Gradle-free manual pipeline described in
   [`manual-build/BUILDING-MANUAL.md`](manual-build/BUILDING-MANUAL.md)
   (the build sandbox used for the release blocked the Gradle daemon's
   network sockets; the pipeline reproduces the official build steps with
   CMake, javac, d8, aapt2, zipalign, and apksigner).

Everything else — emulation behavior, UI, features, and the in-app
About/Credits notices — is unchanged from upstream. The upstream project's
own README is preserved as `README-upstream.md`.

## Building

### Official upstream method

See `imagine/doc/INSTALL-Android` and the EmuFramework documentation in this
tree. In short: the framework's build scripts generate an Android project
under `NES.emu/build/android/`, which is then built with the Gradle wrapper
and the Android NDK.

### Manual method (used for the Play release binary)

See [`manual-build/BUILDING-MANUAL.md`](manual-build/BUILDING-MANUAL.md) and
the scripts in `manual-build/`. Requirements: JDK 21, Android SDK
(platform 36, build-tools 36.0.0), Android NDK, CMake.

## No games included

BitNES contains no games or ROM files. Users supply their own game files.

---

# BitNES（日本語）

BitNESはAndroid向けNES（ファミコン）エミュレータです。**Robert Broglia氏による
[NES.emu](https://github.com/Rakashazi/emu-ex-plus-alpha) の独立したフォーク**であり、
Imagineプラットフォームライブラリ、EmuFrameworkアプリケーションフレームワーク、
およびFCEUXエミュレーションコアを基盤としています。

このリポジトリは、Google Playで配布しているBitNESアプリ
（パッケージ名 `app.bitnes.android`）に対応する完全なソースコードを、
ライセンスの要求に基づき公開するものです。

## ライセンス

BitNESは **GNU General Public License v3.0（GPLv3）** でライセンスされた
フリーでオープンソースのソフトウェアです。全文は `LICENSE`
（`COPYING.GPL` としても保持）をご覧ください。

FCEUXコアはGNU GPL（v2以降）でライセンスされています。このツリー内の
上流の著作権表示とライセンス文はすべて変更なく保持されています。

## 名称とアイコンの権利

上記のGPLが対象とするのはソースコードのみです。**「BitNES」の名称**と
BitNESのアイコンデザイン（金色の「BitNES Pro」バージョンを含む）は、
BitNESの発行者である **KasuFugu Family** のブランディングであり、その
権利は KasuFugu Family に帰属します。GPLは名称やアイコンを自分のブランド
として使う権利までは許諾しません。このコードをフォークまたは再配布する
場合は、名称とアイコンを自前のものに変更してください。これはBitNES自身が
上流のNES.emuから名称とアイコンを変更したのと同じ関係です。詳細は
[`NOTICE.md`](NOTICE.md) をご覧ください。

## クレジット

- **Robert Broglia** — NES.emu、Imagineライブラリ、EmuFrameworkの作者。
  上流プロジェクト: <https://github.com/Rakashazi/emu-ex-plus-alpha>
  / <https://www.explusalpha.com>
- **FCEUX Team** — FCEUXエミュレーションコアの作者。 <https://fceux.com>

BitNESは任天堂とは提携しておらず、任天堂による承認・推奨を受けたものでは
ありません。NESおよびファミコンは任天堂の商標です。

## 上流NES.emuからの変更点

フォークの変更は意図的に最小限にしています：

1. **名称とパッケージID** — アプリ名を「BitNES」に変更
   （`NES.emu/metadata/conf.mk`：`metadata_name = BitNES`、
   `metadata_id = app.bitnes.android`）。本家NES.emuと併存インストールできます。
   アプリ内のタイトルバーには「BitNES 1.0.0」と表示されます。
2. **オリジナルのアイコン** — `NES.emu/res/icons/` のランチャーアイコン、
   アダプティブアイコン、TVバナー、OUYAアイコンをオリジナルデザイン
   （クリーム地にえんじ色の十字と丸）に差し替え。マスター画像と生成
   スクリプトは `manual-build/` にあります（`icon-master-512.png`、
   `make_icons_v2.py`）。
3. **メニュー** — 上流作者のWebサイトへリンクしていた「Online Documentation」
   項目をメインメニューから削除（`EmuFramework/src/gui/MainMenuView.cc`）。
4. **ビルド方法** — 配布バイナリは
   [`manual-build/BUILDING-MANUAL.md`](manual-build/BUILDING-MANUAL.md) に
   記載したGradleを使わない手動パイプラインで組み立てました
   （リリースに使ったビルド環境ではGradleデーモンのソケット通信が遮断されて
   いたため。公式ビルドの手順をCMake、javac、d8、aapt2、zipalign、
   apksignerで再現したものです）。

エミュレーションの動作、UI、機能、アプリ内のAbout/クレジット表示は
上流から変更していません。上流プロジェクト自体のREADMEは
`README-upstream.md` として保持しています。

## ビルド方法

### 公式の方法

このツリー内の `imagine/doc/INSTALL-Android` とEmuFrameworkのドキュメントを
参照してください。概要：フレームワークのビルドスクリプトが
`NES.emu/build/android/` にAndroidプロジェクトを生成し、Gradleラッパーと
Android NDKでビルドします。

### 手動の方法（Play配布バイナリで使用）

`manual-build/BUILDING-MANUAL.md` と `manual-build/` 内のスクリプトを
参照してください。必要なもの：JDK 21、Android SDK（プラットフォーム36、
build-tools 36.0.0）、Android NDK、CMake。

## ゲームは同梱されていません

BitNESにゲームやROMファイルは含まれていません。ゲームファイルは
利用者自身が用意するものです。
