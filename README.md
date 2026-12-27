# 玄関カメラのWebRTC配信

USBカメラとマイクからH.264映像とOpus音声をWebRTCのViewerに配信します。Raspberry Pi 4 Model B相当の端末を想定しています。

[GStreamer](https://gstreamer.freedesktop.org/) で入力を処理し、[Kinesis Video Streams WebRTC C SDK](https://github.com/awslabs/amazon-kinesis-video-streams-webrtc-sdk-c/tree/v1.20.2) のMasterとして送信します。公式の [Masterサンプル](https://github.com/awslabs/amazon-kinesis-video-streams-webrtc-sdk-c/blob/v1.20.2/samples/p2p/kvsWebRTCClientMasterGstSample.c) と [共通処理](https://github.com/awslabs/amazon-kinesis-video-streams-webrtc-sdk-c/tree/v1.20.2/samples/common) を参照し、アプリは公開APIに対してビルドします。

- 最初の視聴者の接続後に入力を開き、最後の視聴者が切断されて約1秒で解放します。接続の消失を検出する時間は別途かかります。
- 入力は視聴者間で共有し、接続と送信待ちは視聴者ごとに管理します。シグナリングの再接続中も既存のメディア送信を継続します。
- 音声入力には指定したマイクを1台だけ使います。映像と音声は録画・保存しません。

## WSL2でビルドと試験

Ubuntuのシェルでこのリポジトリのルートに移動して実行します。C++20、CMake 3.24以上、GStreamer 1.20以上が必要です。SDKとその一部の依存ライブラリを初回のCMake構成時に取得します。

```bash
sudo apt-get update
sudo apt-get install --no-install-recommends \
  build-essential cmake pkg-config m4 git ca-certificates \
  libssl-dev libcurl4-openssl-dev libwebsockets-dev libsrtp2-dev libusrsctp-dev libcap-dev \
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev gstreamer1.0-tools \
  gstreamer1.0-plugins-base gstreamer1.0-plugins-good gstreamer1.0-plugins-bad \
  gstreamer1.0-plugins-ugly gstreamer1.0-alsa clang-format

build="$HOME/.cache/doorbell-dev-v1/build"
cmake -S . -B "$build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$build" --parallel 4
ctest --test-dir "$build" --output-on-failure
clang-format --dry-run --Werror src/*.cpp src/*.hpp tests/*.cpp
```

`doorbell-tests` は合成入力、送信待ち、設定の拒否、接続前の待機を検査します。

`doorbell-loopback` はAWSに接続せず、合成映像と試験音をWebRTCで配信する試験用プロセスです。試験プログラムからパイプ経由で起動し、シグナリングに標準入出力を使います。接続情報を含むため、端末やログに出力しないでください。

## AWSに接続する場合

`doorbell` はAWSに接続する実行ファイルです。`DOORBELL_INPUT=test` でもシグナリングにはAWSを使います。クラウドに接続しない試験には上記の `doorbell-loopback` を使います。

1. 配信端末のリポジトリ外で環境専用の秘密鍵とCSRを作ります。下記の例は新しい空のディレクトリで1回だけ実行します。既存の鍵を上書きしないでください。
2. 秘密鍵は端末に残し、CSRからAWS IoTの端末証明書を発行します。証明書を有効にし、対象のThingと、ロールエイリアスに対して `iot:AssumeRoleWithCertificate` を許可するIoTポリシーを証明書に関連付けます。
3. 発行された証明書をAWS IoTの `DescribeCertificate` で取得して端末に設置します。秘密鍵と実行設定は配信ユーザーだけが読み取れるようにします。

```bash
umask 077
openssl req -new -newkey rsa:2048 -noenc -subj '/CN=doorbell' -keyout device.key -out device.csr
```

| 環境変数 | 内容 |
| --- | --- |
| `AWS_DEFAULT_REGION` | `ap-northeast-1` |
| `KVS_CHANNEL_NAME` | 対象環境のシグナリングチャネル名 |
| `AWS_IOT_CORE_THING_NAME` | 端末証明書に関連付けたThingの名前 |
| `AWS_IOT_CORE_ROLE_ALIAS` | 対象チャネルにMasterとして接続できるIAMロールを指定したAWS IoTのロールエイリアス名 |
| `AWS_IOT_CORE_CREDENTIAL_ENDPOINT` | AWS IoTの `iot:CredentialProvider` エンドポイントのホスト名。スキームなし |
| `AWS_IOT_CORE_CERT` / `AWS_IOT_CORE_PRIVATE_KEY` | デバイス証明書と対応する秘密鍵の絶対パス |
| `AWS_KVS_CACERT_PATH` | 信頼するCA証明書の絶対パス |
| `DOORBELL_INPUT` | 合成入力は `test`。USB機器では `h264`、`mjpeg`、`yuyv` のいずれか |

環境変数を設定後、`"$build/doorbell"` を実行します。終了はSIGINTまたはSIGTERMです。プロセスは [AWS IoT認証情報プロバイダー](https://docs.aws.amazon.com/iot/latest/developerguide/authorizing-direct-aws.html) から一時認証情報を取得します。

## PiとUSB機器の設定

以下は実機で確認する項目です。`v4l2-ctl` と `arecord` はそれぞれ `v4l-utils` と `alsa-utils` に含まれます。

```bash
ls -l /dev/v4l/by-id/ /dev/v4l/by-path/
ls -l /dev/snd/by-id/ /dev/snd/by-path/
arecord -l
v4l2-ctl --device "$DOORBELL_CAMERA" --list-formats-ext
```

- `DOORBELL_CAMERA` は `/dev/v4l/by-id/` または `/dev/v4l/by-path/` 配下の映像入力に設定します。1280×720、15fpsの対応を確認します。
- `DOORBELL_MIC` は `/dev/snd/by-id/` または `/dev/snd/by-path/` 配下にある玄関用の固定リンクに設定します。リンク先の `controlC番号` からALSAのカードを解決し、キャプチャデバイス0を開きます。カメラ内蔵マイクも外付けUSBマイクも同じ指定方法です。
- 同型機のIDを区別できない場合はポートを固定して `by-path` を使います。マイクを別のポートへ移したときは設置を再確認します。指定機器が消えた場合は音声だけを停止し、同じ固定リンクで開き直します。
- `h264` はConstrained Baseline Level 3.1の入力を再エンコードせず送ります。非対応の場合は `mjpeg` か `yuyv` を選び、`DOORBELL_ENCODER` に `v4l2` (既定) または `x264` を設定します。`gst-inspect-1.0 v4l2h264enc` でハードウェア対応を確認します。

実機ではカメラの出力形式、最初の映像までの時間、音ずれ、USBの抜き差し後の入力、長時間の温度と負荷を確認します。WSL2の合成入力だけでは判定できません。
