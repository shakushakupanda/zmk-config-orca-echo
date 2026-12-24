# zmk-config-orca-echo

Keychron Orca echo を USB 接続で使うための、非公式の ZMK ファームウェアです。Keychron とは関係ありません。

> [!WARNING]
> - **自己責任で使ってください。** 書き込みに失敗すると、キーボードが動かなくなるおそれがあります。保証も受けられなくなる可能性があります。
> - 確認したのは**日本版（USB ID `3434:048D`）だけ**です。
> - **Bluetooth、2.4GHz、LED は動きません。** 純正ファームに戻せば使えます。
> - 純正への書き戻しの手順は用意していますが、実機ではまだ確認していません。

## できること

- 左右のキー、トラックボール、左右のパッド、左手のホイール
- 最大16レイヤー、コンボ、mod-tap / layer-tap（クリックにも長押しを付けられます）
- 自動マウスレイヤー、ボールでのスクロール
- ブラウザの設定画面（`docs/index.html`）から、キーマップ、flavor、DPI などを変更

書き換えるのは右手のメインのマイコンだけです。左手と無線用のマイコンは純正のまま使います。

## GitHub Actions でビルドする

1. このページの **Use this template** → **Create a new repository** を押し、**Private** を選んで作る
2. 作ったリポジトリの **Actions** タブを開く。ワークフローが無効なら有効にする
3. `config/orca_echo_right.keymap` を編集してコミットする（そのまま使うなら、**Build firmware** の **Run workflow** を押す）
4. 終わったら、実行結果の **Artifacts** から `orca_echo_right` をダウンロードして展開する

> [!IMPORTANT]
> **Fork や公開リポジトリでは、ビルドの確認だけを行い、ファームはダウンロードできません。** 理由は「ライセンス」を見てください。

初期のキーマップは、作者の [moNa2 v2](https://github.com/shakushakupanda/zmk-config-moNa2-v2) を US 配列の前提で移したものです。

## 書き込む

1. 右手だけを USB で直接つなぎ、Keychron Launcher を閉じる
2. Chrome か Edge で `docs/index.html` を開き、「ファームを書き込む」から `orca_echo_right.bin` を選ぶ
3. 検証に通ったら「入れ替える」を押し、**終わるまで USB を抜かない**

コマンドでも書き込めます。

```sh
pip install hidapi
python3 tools/orca_flash.py install orca_echo_right.bin
```

キーマップは本体に保存されます。`.keymap` を編集したファームを書き込むと、**画面で変えた内容は消え、新しい初期値になります**。残したいときは、先に画面の「書き出す」で保存してください。`.keymap` が同じなら、書き込んでも消えません。

## 純正に戻す

自作ファームを書き込む前に、純正ファームを手元に保存しておいてください。

```sh
python3 tools/orca_probe.py fetch      # Launcher と同じ配布元から stock/ に保存
```

戻すときは、書き込みの手順で `stock/` の `.bin` を選びます。純正ファームはこのリポジトリには含めていません。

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
| `config/`、`firmware/app/boards/` | [MIT](LICENSES/MIT-ZMK.txt)（ZMK 由来） |
| `firmware/keychron-zmk.patch` のうち `app/src/launcher/` | [GPL-2.0-or-later](LICENSES/GPL-2.0-or-later.txt)（QMK 由来） |
| 同じパッチのそれ以外 | [MIT](LICENSES/MIT-ZMK.txt)（ZMK 由来） |

**ビルドしたファーム（`.bin`）を他の人に渡したり、公開したりしないでください。** 自分用にビルドして使うためのものです。

ファームには GPL のコードと、ソースが公開されていない Realtek のライブラリが一緒に入ります。GPL は、バイナリを渡すときに全体のソースを提供することを求めているため、条件を満たせません。ほかにも、Realtek の「All rights reserved」とだけ書かれ、再配布の条件が分からないファイルが Keychron のソースに含まれています。

Keychron、QMK、ZMK、Realtek とは関係のない、個人のプロジェクトです。
