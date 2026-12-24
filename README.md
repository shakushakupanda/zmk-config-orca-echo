# zmk-config-orca-echo

Keychron Orca echo を USB、Bluetooth、2.4GHz（付属レシーバー）で使うための、非公式の ZMK ファームウェアです。Keychron とは関係ありません。

**設定画面（Orca echo Studio）：<https://shakushakupanda.github.io/zmk-config-orca-echo/>**（Chrome か Edge で開きます）

> [!WARNING]
> - **自己責任で使ってください。** 書き込みに失敗すると、キーボードが動かなくなるおそれがあります。保証も受けられなくなる可能性があります。
> - 確認したのは**日本版（USB ID `3434:048D`）だけ**です。
> - **無線のときも自動で電源が切れません。** 電池が早く減るので、使わないときはスイッチを切ってください。

## できること

- 左右のキー、トラックボール、左右のパッド、左手のホイール
- 最大16レイヤー、コンボ（24個）、マクロ（16個、各96手順）、mod-tap / layer-tap（クリックにも長押しを付けられます）
- 自動マウスレイヤー、ボールでのスクロール、精密モード、余韻のあるなめらかなスクロール
- Bluetooth で3台まで登録して切り替え
- 付属の 2.4GHz レシーバー。設定画面で「無線」→「2.4GHz」をキーに割り当て、レシーバーを挿し直してから、スイッチを 2.4G にしてそのキーを3秒押し続けるとペアリングします
- 相手の OS に合わせて中身が変わるショートカットキー（コピーなら Mac は ⌘C、Windows は Ctrl+C）
- つないだ相手の OS（Windows、Mac、Linux）に合わせて、最初のレイヤーを切り替え
- 充電中は赤い LED を点灯
- ブラウザの[設定画面](https://shakushakupanda.github.io/zmk-config-orca-echo/)から、キーマップ、コンボ、マクロ、flavor、DPI などを変更

書き換えるのは右手のメインのマイコンだけです。左手と無線用のマイコンは純正のまま使います。

> [!TIP]
> 作り方、書き込み方、公式への戻し方は、**[動く図つきの説明](https://shakushakupanda.github.io/zmk-config-orca-echo/#guide)**でも見られます。

## GitHub Actions でビルドする

1. このページの **Use this template** → **Create a new repository** を押し、**Private** を選んで作る
2. 作ったリポジトリの **Actions** タブを開く。ワークフローが無効なら有効にする
3. `config/orca_echo_right.keymap` を編集してコミットする（そのまま使うなら、**Build firmware** の **Run workflow** を押す）
4. 終わったら、実行結果の **Artifacts** から `orca_echo_right` をダウンロードして展開する

> [!IMPORTANT]
> **Fork や公開リポジトリでは、ビルドの確認だけを行い、ファームはダウンロードできません。** 公開リポジトリの Fork は非公開にできず、できたファームをだれでもダウンロードできてしまうためです。くわしくは「ライセンス」を見てください。

初期のキーマップは、作者の [moNa2 v2](https://github.com/shakushakupanda/zmk-config-moNa2-v2) を US 配列の前提で移したものです。

## 書き込む

1. 右手だけを USB で直接つなぎ、Keychron Launcher を閉じる
2. Chrome か Edge で[設定画面](https://shakushakupanda.github.io/zmk-config-orca-echo/)を開き、「ファームを書き込む」から `orca_echo_right.bin` を選ぶ
3. 検証に通ったら「入れ替える」を押し、**終わるまで USB を抜かない**

コマンドでも書き込めます。

```sh
pip install hidapi
python3 tools/orca_flash.py install orca_echo_right.bin
```

キーマップは本体に保存されます。`.keymap` を編集したファームを書き込むと、**画面で変えた内容は消え、新しい初期値になります**。残したいときは、先に画面の「書き出す」で保存してください。`.keymap` が同じなら、書き込んでも消えません。

## 純正に戻す

設定画面の「公式ファームに戻す」を押すと、Keychron のサーバーから公式ファーム（1.0.1）を取得し、確認済みのものと一致したときだけ書き戻します。キーマップと設定は消えるので、先にファイルへ保存します。

書き戻したら、[Keychron Launcher](https://launcher.keychron.com/) でキーボードをリセットしてください。自作ファームの設定が残らず、元通りになります。

また自作ファームに変えるときは、設定画面の「ファームを書き込む」から同じ手順で書き込みます。

取得できなくなったときのために、手元にも保存しておくと安心です。純正ファームはこのリポジトリには含めていません。

```sh
python3 tools/orca_probe.py fetch      # Launcher と同じ配布元から stock/ に保存
```

保存した `.bin` は、書き込みの画面の「ファイルを選ぶ」で選べます。

## 手元でビルドする（Linux）

```sh
sudo apt install cmake ninja-build gperf device-tree-compiler gcc-arm-none-eabi libnewlib-arm-none-eabi
python3 -m venv .venv && . .venv/bin/activate
pip install -r requirements.txt
./build.sh                             # out/orca_echo_right.bin
```

## 中身

| 場所 | 内容 |
|---|---|
| `config/` | キーマップと設定。普段編集するのはここだけ |
| `firmware/app/` | Orca echo 用に追加したコード |
| `firmware/keychron-zmk.patch` | [Keychron/zmk](https://github.com/Keychron/zmk)（`rtl8762g` ブランチ）への変更 |
| `docs/index.html` | 設定と書き込みの画面 |
| `tools/` | 書き込みと診断のコマンド |

Keychron、Zephyr、Realtek のコードは含めず、ビルド時に固定した版を取得します。

## ライセンス

| 対象 | ライセンス |
|---|---|
| このリポジトリで新しく書いたもの | [0BSD](LICENSE)（表示なしで自由に使えます） |
| `config/`、`firmware/app/boards/`、`firmware/keychron-zmk.patch` | [MIT](LICENSES/MIT-ZMK.txt)（ZMK 由来） |

**ビルドしたファーム（`.bin`）を他の人に渡したり、公開したりしないでください。** 自分用にビルドして使うためのものです。

ファームには、ビルドのときに Keychron の公開リポジトリから取得する Realtek のファイルが入ります。その中に、再配布の条件がはっきりしないもの（ソースのないライブラリと、「All rights reserved」とだけ書かれたファイル）があるためです。

Keychron のソースにある QMK 由来の部分（GPL、`app/src/launcher`）は使っていません。設定画面との通信、キーマップの保存、マウスキーは、このリポジトリの `firmware/app/src/orca_echo` にある別のコードで動きます。

Keychron、QMK、ZMK、Realtek とは関係のない、個人のプロジェクトです。
