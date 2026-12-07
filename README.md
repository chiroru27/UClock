# UClock — Windows 11 (26H2) 対応 カスタムタスクバー時計

![UClock アイコン](docs/banner.png)

Windows 11 の XAML ベース新タスクバー（上配置・細い状態を含む）に対応した、軽量・完全ポータブルなカスタムタスクバー時計です。

## 主な特徴

![UClock 時計書式の設定画面](docs/settings-ui.png)

- **完全ポータブル・外部依存ゼロ（`/MT` 静的リンク）**: 配布は `UClock.exe` と `UClockCore.dll` の 2 ファイルのみ。Visual C++ 再頒布可能パッケージ未導入の Windows 11 PC でもそのまま動作し、初回起動時に `uclock.ini` を自動生成します。
- **XAML TAP 注入（`InitializeXamlDiagnosticsEx`）**: PDB シンボルや外部フックライブラリに依存せず、`explorer.exe` 内の XAML ビジュアルツリーへ安全に接続します。
- **上配置・細いタスクバーでの見切れ（クリップ）解除**: 時計 `TextBlock` の `LineHeight`（行間）・`FontSize`・`Margin` および親コンテナの `MaxHeight` / `Padding` / `Margin` 制限を自動緩和します（設定 GUI から即時 ON/OFF 切替可能）。
- **時計書式の設定 GUI（リアルタイムプレビュー＆フォント書体一覧）**: プリセット書式・自由書式（`yyyy/mm/dd(ddd)\nHH:nn:ss` 等）・インストール済みフォントの書体プレビュー付きドロップダウン・サイズ・行間・太さ・余白を、ちらつきのないプレビューで確認しながら即時反映できます。
- **スッキリした右クリックメニュー & Shift キー上級者モード**:
  - **通常右クリック**: 「時計書式の設定...」「現在日時をコピー」「タスク マネージャー」「Windows 起動時に自動起動」「UClock を終了（標準時計に戻す）」
  - **Shift 押下中（メニュー表示中の Shift 押下／Shift + 右クリック）**: 「設定ファイルを開く (uclock.ini)」「設定を再読み込み」が追加され、最下部が **「UClock 終了＋エクスプローラー再起動」** に切り替わります。
- **レジストリ不使用のスタートアップ登録**: `shell:startup` に `UClock.lnk` ショートカットを作成・削除する方式のため、レジストリを汚さず管理できます。

---

## 使い方

1. 任意のフォルダに `UClock.exe` と `UClockCore.dll` を配置し、`UClock.exe` を **通常権限（管理者不要）** で実行します。
   - 初回起動時に同フォルダへ `uclock.ini` が自動生成されます。
2. タスクバーの時計を **右クリック** して操作します：
   - **時計書式の設定...**: GUI で書式・フォント・サイズ・行間・余白をリアルタイム確認しながら即時変更できます（起動中に `UClock.exe` を再実行しても開けます）。
   - **Windows 起動時に自動起動**: チェックを入れるとスタートアップフォルダ（`shell:startup`）にショートカットを作成します。
   - **UClock を終了（標準時計に戻す）**: すべての変更を元に戻し、`explorer.exe` を再起動せずに終了します。
   - **Shift キーを押している間**: 「設定ファイルを開く (uclock.ini)」「設定を再読み込み」「UClock 終了＋エクスプローラー再起動（DLL ロック完全解除）」が表示されます。
3. コマンドライン制御：
   - `UClock.exe --settings` : 時計書式の設定画面を開く
   - `UClock.exe --reload` : `uclock.ini` を再読み込み
   - `UClock.exe --unload` : UClock を安全終了して標準時計へ復元
   - `UClock.exe --unload-restart` : 安全終了後に `explorer.exe` を再起動

---

## ビルド手順（Windows 11 / MSVC + CMake）

サードパーティライブラリへの外部依存がないため、オフライン環境でもそのままビルドできます。

### 前提環境
- **Visual Studio 2022** または **Build Tools for Visual Studio 2022**
  - ワークロード：**C++ によるデスクトップ開発**（MSVC x64・Windows 11 SDK 10.0.22621.0 以降・CMake ツール）

### コマンドラインでのビルド

```powershell
# 1. CMake 構成
cmake -S . -B build -G "Visual Studio 17 2022" -A x64

# 2. Release ビルド
cmake --build build --config Release
```

※ OneDrive 配下や日本語を含むパスでビルドが不安定な場合は、`-B C:\tmp\uclock-build` のように英数字のみのパスをビルド先に指定してください。

ビルドが完了すると、ポータブル配布に必要な 2 ファイルが以下に生成されます：

```text
build\bin\Release\
├── UClock.exe
└── UClockCore.dll
```

---

## ご利用上の注意・免責事項

- **Windows SmartScreen の警告について**: 個人開発の未署名バイナリのため、ダウンロード初回起動時に「Windows によって PC が保護されました」と表示される場合があります。内容をご確認の上、「詳細情報」→「実行」で起動してください（ソースコードからご自身でビルドすることも可能です）。
- **OS アップデートによる仕様変更**: `explorer.exe` 内部の XAML ビジュアルツリーへ接続する性質上、将来の Windows Update によって時計の要素構造が変更される可能性があります。万一表示が変わらない場合は、`uclock.ini` の `[Advanced]` で `EnableLog=1`・`DumpVisualTree=1` を設定して確認し、`TargetElementName=` で手動指定できます。
- 本ソフトウェアは無保証（MIT License）で提供されます。ご利用は自己責任にてお願いいたします。

---

## トラブルシューティング

1. **細いタスクバーで文字が上下に見切れる場合**
   - 「時計書式の設定...」で **サイズ**（例：`10.0`〜`11.0`）と **行間**（例：`11.0`〜`12.0`）を調整し、「適用」で微調整してください。
2. **アップデート時に `UClockCore.dll` が上書きできない場合**
   - 時計を右クリックし、**Shift キーを押しながら「UClock 終了＋エクスプローラー再起動」** を実行すると、`explorer.exe` 側の DLL ロックが完全に解除されます。

---

## ライセンス

[MIT License](LICENSE) — Copyright (c) 2026 chiroru

フォーク・改造・再配布・Issue / PR など自由にご活用ください！
