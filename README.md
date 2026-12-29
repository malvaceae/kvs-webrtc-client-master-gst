# kvs-webrtc-client-master-gst

USBカメラとマイクからH.264映像とOpus音声をWebRTCのViewerに配信します。USBスピーカーを設定すると、Viewerからの音声を再生しながら同時に話せます。Raspberry Pi 4 Model B相当の端末を想定しています。

[GStreamer](https://gstreamer.freedesktop.org/) で入力を処理し、[Kinesis Video Streams WebRTC C SDK](https://github.com/awslabs/amazon-kinesis-video-streams-webrtc-sdk-c/tree/v1.20.2) のMasterとして送信します。公式の [Masterサンプル](https://github.com/awslabs/amazon-kinesis-video-streams-webrtc-sdk-c/blob/v1.20.2/samples/p2p/kvsWebRTCClientMasterGstSample.c) と [共通処理](https://github.com/awslabs/amazon-kinesis-video-streams-webrtc-sdk-c/tree/v1.20.2/samples/common) を参照し、アプリは公開APIに対してビルドします。

- 最初の視聴者の接続後に入力を開き、最後の視聴者が切断されて約1秒で解放します。接続の消失を検出する時間は別途かかります。
- 視聴要求の待機中もSDKにICE設定の有効期限を確認します。通常は[有効期間300秒](https://docs.aws.amazon.com/kinesisvideostreams/latest/APIReference/API_signaling_IceServer.html)の[残り30秒](https://github.com/awslabs/amazon-kinesis-video-streams-webrtc-sdk-c/blob/v1.20.2/src/source/Signaling/Signaling.h#L21)でKVSから再取得するため、視聴者がいなくても約4分30秒ごとに通信します。更新中に届いた新規要求は更新完了後に処理します。
- 入力は視聴者間で共有し、接続と送信待ちは視聴者ごとに管理します。シグナリングの再接続中も既存のメディア送信を継続します。
- 映像の左上に [clockoverlay](https://gstreamer.freedesktop.org/documentation/pango/clockoverlay.html) で配信端末の日時を `YYYY-MM-DD HH:MM:SS` (24時間表記) で合成します。端末のタイムゾーンと時刻同期を `timedatectl` で確認してください。
- AndroidエミュレータのChromeで解像度を誤認して映像が緑色になるため、H.264の各フレームの先頭にある区切り情報 (AUD) を送信前に除きます。復号に必要なSPSとPPSは保持します。
- 音声入力には指定したマイクを1台だけ使います。映像と音声は録画・保存しません。

## 双方向通話

同時に2接続から送話できます。受信したOpusをスピーカー用に復号し、48kHzのモノラルで合成して音量を制限します。マイクには再生音を参照するエコー除去を適用します。他の通話対応Viewerには視聴のみの接続も含め、送信元ごとのOpusを再エンコードせずに中継します。送信元自身には返しません。スピーカーが切断されたときは通話を終了し、視聴を維持します。

Viewerは受信用のH.264、送受信用のOpus、中継受信用のOpus2本の順にトランシーバーを作り、順序保証付きのDataChannel `talk-v1` を開いてからOfferを送ります。通常の映像と音声だけのViewerも視聴できます。

1. Masterの `ready` (合成入力では `test`) を待ちます。以降の `n` は接続ごとに1から増やす要求番号です。
2. Viewerの `start n` に対し、出力が使えるときは `granted n`、満員なら `busy n` が届きます。マイクを開くのは許可後です。準備ができたら `begin n` を送り、`active n` を受けて送話します。
3. 開始要求後は1.5秒ごとに `ping n` を送り、`pong n` を確認します。7秒間の応答途絶、開始待ちが30秒を超えた場合、出力異常などで枠を解放し、通知できる場合は `ended n` を返します。
4. 中止・終了時は端末のマイクを閉じて `stop n` を送ります。通信の切断時にもマイクを閉じてください。再接続時は再度開始操作が必要です。

## WSL2でビルドと試験

Ubuntuのシェルでこのリポジトリのルートに移動して実行します。C++20、CMake 3.24以上、GStreamer 1.20以上が必要です。SDKとその一部の依存ライブラリを初回のCMake構成時に取得します。

SDKのv1.20.2にはCMakeで次の修正を適用します。SDKの更新時は、それぞれ引き続き必要か確認してください。

1. [送信時の待機解除](patches/kvs-signaling-wakeup.patch)。ICE設定の更新後に次の通信まで応答を送れない場合があるため、別スレッドから [libwebsocketsの待機を解除](https://libwebsockets.org/lws-api-doc-v4.3-stable/html/group__service.html) し、イベントループ側で書き込みを要求します。
2. [切断と再接続の処理](patches/kvs-signaling-reconnect.patch)。[KVSからの切断通知](https://docs.aws.amazon.com/kinesisvideostreams-webrtc-dg/latest/devguide/Disconnect.html) を受けたスレッドが自分自身の終了を待たないよう、接続を閉じてSDKの再接続スレッドに処理を引き継ぎます。送信中のバッファは処理が終わるまで解放せず、未送信のまま切断した場合は送信失敗を返します。
3. [Opusの欠番待ち](patches/kvs-opus-jitter.patch)。音声のパケットが抜けた際、後続の音声が最大2秒分止まるため、Opusの待ち幅を120msに短縮します。アプリではSDKの滞留時間も考慮し、送話許可より前に受信した音声と200ms以上前の音声を破棄します。

`FETCHCONTENT_SOURCE_DIR_KVS` で取得済みのSDKを指定するときは、あらかじめSDKのルートで `patch -p1` を使って上記の順に修正を適用してください。CMakeは外部のソースを変更せず、修正がなければビルド前に停止します。

```bash
sudo apt-get update
sudo apt-get install --no-install-recommends \
  build-essential cmake pkg-config m4 git patch ca-certificates \
  libssl-dev libcurl4-openssl-dev libwebsockets-dev libsrtp2-dev libusrsctp-dev libcap-dev libopus-dev \
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev gstreamer1.0-tools \
  gstreamer1.0-plugins-base gstreamer1.0-plugins-good gstreamer1.0-plugins-bad \
  gstreamer1.0-plugins-ugly gstreamer1.0-alsa gstreamer1.0-x fonts-dejavu-mono clang-format
gst-inspect-1.0 clockoverlay >/dev/null

build="$HOME/.cache/kvs-webrtc-client-master-gst/build"
cmake -S . -B "$build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$build" --parallel 4
ctest --test-dir "$build" --output-on-failure
clang-format --dry-run --Werror src/*.cpp src/*.hpp tests/*.cpp
```

`kvs-webrtc-client-master-gst-tests` は合成入力、送信待ち、設定の拒否、接続前の待機を検査します。

`calls` は通話の許可、失効、音声の中継、合成音の出力を検査します。`opus-jitter` はRTP欠番後の音声再開を、`signaling-wakeup` はローカルソケットでの待機解除と再接続通知を検査します。後者2つは修正対象のSDK内部の関数を呼びます。

`kvs-webrtc-client-master-gst-loopback` はAWSに接続せず、合成映像と試験音をWebRTCで配信する試験用プロセスです。試験プログラムからパイプ経由で起動し、シグナリングに標準入出力を使います。接続情報を含むため、端末やログに出力しないでください。

## AWSに接続する場合

`kvs-webrtc-client-master-gst` はAWSに接続する実行ファイルです。`KVS_MASTER_INPUT=test` でもシグナリングにはAWSを使います。クラウドに接続しない試験には上記の `kvs-webrtc-client-master-gst-loopback` を使います。

1. 配信端末のリポジトリ外で環境専用の秘密鍵とCSRを作ります。下記の例は新しい空のディレクトリで1回だけ実行します。既存の鍵を上書きしないでください。
2. 秘密鍵は端末に残し、CSRからAWS IoTの端末証明書を発行します。証明書を有効にし、対象のThingと、ロールエイリアスに対して `iot:AssumeRoleWithCertificate` を許可するIoTポリシーを証明書に関連付けます。
3. 発行された証明書をAWS IoTの `DescribeCertificate` で取得して端末に設置します。秘密鍵と実行設定は配信ユーザーだけが読み取れるようにします。

```bash
umask 077
openssl req -new -newkey rsa:2048 -noenc -subj '/CN=kvs-webrtc-client-master-gst' -keyout device.key -out device.csr
```

| 環境変数 | 内容 |
| --- | --- |
| `AWS_DEFAULT_REGION` | `ap-northeast-1` |
| `KVS_CHANNEL_NAME` | 対象環境のシグナリングチャネル名 |
| `AWS_IOT_CORE_THING_NAME` | 端末証明書に関連付けたThingの名前 |
| `AWS_IOT_CORE_ROLE_ALIAS` | 対象チャネルにMasterとして接続できるIAMロールを指定したAWS IoTのロールエイリアス名 |
| `AWS_IOT_CORE_CREDENTIAL_ENDPOINT` | AWS IoTの `iot:CredentialProvider` エンドポイントのホスト名。スキームなし |
| `AWS_IOT_CORE_CERT` / `AWS_IOT_CORE_PRIVATE_KEY` | デバイス証明書と対応する秘密鍵の絶対パス |
| `AWS_KVS_CACERT_PATH` | KVSとIoTのサーバー検証用にAmazon Root CA 1単体のPEMを指定。Ubuntuでは `/etc/ssl/certs/Amazon_Root_CA_1.pem` |
| `KVS_MASTER_INPUT` | 合成入力は `test`。USB機器では `h264`、`mjpeg`、`yuyv` のいずれか |
| `KVS_MASTER_VIDEO_DEVICE` / `KVS_MASTER_AUDIO_DEVICE` | USB機器を使う場合の映像と音声の固定パス |
| `KVS_MASTER_SPEAKER_DEVICE` | USBスピーカーの固定リンク。USB入力で未指定なら視聴のみ |
| `KVS_MASTER_SPEAKER_PCM` | 指定したスピーカーのALSA再生デバイス番号 (既定は0) |
| `KVS_MASTER_ENCODER` | USBカメラの全入力形式で `v4l2` (既定) または `x264`。合成入力では常に `x264` |

この構成のlibwebsocketsでは、複数の証明書を連結したCAバンドルを指定すると、IoTの認証に成功してもKVSのチャネル照会でサーバー証明書の検証に失敗する場合があります。端末の証明書とCA証明書は別のファイルです。

環境変数を設定後、`"$build/kvs-webrtc-client-master-gst"` を実行します。終了はSIGINTまたはSIGTERMです。プロセスは [AWS IoT認証情報プロバイダー](https://docs.aws.amazon.com/iot/latest/developerguide/authorizing-direct-aws.html) から一時認証情報を取得します。

## Raspberry Pi OSで合成入力を常駐させる

[systemdユニット](kvs-webrtc-client-master-gst.service) は専用ユーザーで動作し、USBカメラやマイクにアクセスできない設定です。起動するとKVSで視聴要求を待ちます。最初の接続後に白い球が動く映像と517Hzの試験音を生成し、最後の視聴者の離脱後に生成を止めます。

合成入力ではUSB機器の設定を使いません。通話の受信音は `fakesink` に渡すため端末から音は出ません。他の通話対応Viewerへの中継は有効です。

### 初回の配置

Pi上で[ビルドと試験](#wsl2でビルドと試験)の手順を実行し、同じシェルで次を実行します。`runtime` には配信用の実行ファイルとSDKの共有ライブラリが入ります。GStreamerとOSのライブラリは引き続き必要です。日時の合成には `gstreamer1.0-x` に含まれるPangoプラグインを使います。デスクトップ環境は不要です。

```bash
name=kvs-webrtc-client-master-gst
stage=$(mktemp -d)
(umask 022; cmake --install "$build" --prefix "$stage" --component runtime)
sudo useradd --system --user-group --no-create-home --home-dir /nonexistent --shell /usr/sbin/nologin "$name"
sudo install -d -m 0755 "/opt/$name"
sudo cp -a --no-preserve=ownership "$stage/bin" "$stage/lib" "/opt/$name/"
sudo install -d -m 0700 "/etc/$name"
sudo install -m 0644 "$name.service" /etc/systemd/system/
```

[AWSに接続する場合](#awsに接続する場合)に従って端末で鍵とCSRを作成し、対応する証明書を発行します。`/etc/kvs-webrtc-client-master-gst/` に秘密鍵を `device.key`、証明書を `device.crt`、接続設定を `connection.env` として置きます。3ファイルともroot所有のモード600にします。systemdが実行中のサービス専用の領域に鍵と証明書を渡します。サーバー検証用の `/etc/ssl/certs/Amazon_Root_CA_1.pem` が読めることも確認します。

`connection.env` の例です。接続先、Thing名、ロールエイリアス、チャネル名は配信先に合わせて変更してください。

```ini
KVS_MASTER_INPUT=test
AWS_DEFAULT_REGION=ap-northeast-1
AWS_IOT_CORE_CREDENTIAL_ENDPOINT=example.credentials.iot.ap-northeast-1.amazonaws.com
AWS_IOT_CORE_THING_NAME=sample-camera
AWS_IOT_CORE_ROLE_ALIAS=sample-master
KVS_CHANNEL_NAME=sample-channel
```

### 起動と確認

同じチャネルで動作中のMasterを停止してから起動します。

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now kvs-webrtc-client-master-gst.service
systemctl is-enabled kvs-webrtc-client-master-gst.service
systemctl is-active kvs-webrtc-client-master-gst.service
sudo journalctl -u kvs-webrtc-client-master-gst.service -b -n 20
```

ログに「視聴要求を待っています」が出てから、Viewerで映像と音声を確認します。全員が視聴を終了すると「配信停止」が出ます。異常終了時は15秒後に再起動します。設定や証明書の変更後は `sudo systemctl restart kvs-webrtc-client-master-gst.service`、自動起動を解除して停止する場合は `sudo systemctl disable --now kvs-webrtc-client-master-gst.service` を実行します。

USB入力に切り替えるときは、下記の機器の確認と入力設定に加え、systemdのドロップインで `PrivateDevices=yes` によるデバイスの隔離を解除し、サービスに映像・音声デバイスの利用権限を付与します。

## PiとUSB機器の設定

以下は実機で確認する項目です。`v4l2-ctl` と `arecord` はそれぞれ `v4l-utils` と `alsa-utils` に含まれます。

```bash
ls -l /dev/v4l/by-id/ /dev/v4l/by-path/
ls -l /dev/snd/by-id/ /dev/snd/by-path/
arecord -l
aplay -l
v4l2-ctl --device "$KVS_MASTER_VIDEO_DEVICE" --list-formats-ext
```

- `KVS_MASTER_VIDEO_DEVICE` は `/dev/v4l/by-id/` または `/dev/v4l/by-path/` 配下の映像入力に設定します。1280×720、15fpsの対応を確認します。
- `KVS_MASTER_AUDIO_DEVICE` は `/dev/snd/by-id/` または `/dev/snd/by-path/` 配下にある配信用マイクの固定リンクに設定します。リンク先の `controlC番号` からALSAのカードを解決し、キャプチャデバイス0を開きます。カメラ内蔵マイクも外付けUSBマイクも同じ指定方法です。
- `KVS_MASTER_SPEAKER_DEVICE` は再生先の `/dev/snd/by-id/` または `/dev/snd/by-path/` 配下の固定リンクです。`aplay -l` で再生デバイス番号を確認し、0以外なら `KVS_MASTER_SPEAKER_PCM` に指定します。カード番号は固定リンクから解決します。
- 同型機のIDを区別できない場合はポートを固定して `by-path` を使います。マイクやスピーカーが切断された場合は映像を維持して通話を終了します。マイクは同じ固定リンクで開き直します。スピーカーは他の出力に切り替えず、再接続後にViewerから改めて通話を開始します。
- `h264` と `mjpeg` は復号し、`yuyv` は色変換してから日時を合成し、H.264 Constrained Baseline Level 3.1にエンコードします。`v4l2` は `gst-inspect-1.0 v4l2h264enc` でハードウェア対応を確認します。`h264` の復号器は `v4l2` では自動選択し、`x264` ではソフトウェアに限定します。

実機ではカメラの出力形式、最初の映像までの時間、音ずれ、USBの抜き差し、長時間の温度と負荷を確認します。スピーカーは小さい音量から始め、同時に話したときの聞き取りやすさ、エコーとハウリングを確認します。WSL2の合成入力だけでは判定できません。
