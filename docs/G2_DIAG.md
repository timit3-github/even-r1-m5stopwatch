<!-- SPDX-License-Identifier: BSL-1.0
Copyright (c) 2026 even-r1-esp32s3 contributors. -->
# アプリで接続済みでもG2を操作できないとき

0.3.3では、G2による通知の購読を確認できない場合にも、登録済みのG2に操作を送れるようにしました。
更新にあたってNVSの消去やペアリング解除は不要です。[ビルド・書き込み手順](BUILD.md)を参照してください。

## 接続状態の確認

1. G2とEvenアプリを接続し、StopWatchを起動します。再接続には数分かかることがあります。
2. USBシリアルで `status` を入力し、`LINK` と `G2_ROUTE` の同じ `conn` を確認します。
3. `ready=1` なら、コンソールで `d` を入力してG2の表示を確認します。
   次に青ボタンの二度押しを試します。待機中は物理ボタンで復帰できます。

次の例では、どちらも操作を送信できます。1行目は操作の設定から始まった場合、
2行目は接続要求と操作の設定の両方を受信した場合です。

```text
G2_ROUTE conn=2 enabled=1 ch1=0 cccd_seen=0 seen88=0 seen85=1 target=1 route=compat ready=1
G2_ROUTE conn=2 enabled=1 ch1=0 cccd_seen=0 seen88=1 seen85=1 target=1 route=compat ready=1
```

| ログ | 意味と確認点 |
|---|---|
| `role=phone` のみ | アプリと接続済み。G2の直接接続を待ちます。 |
| `route=subscribed` | G2がchannel 1を購読しています。従来どおり送信します。 |
| `route=compat` | 通知の購読を確認できない場合に、登録済みのG2から接続要求または操作の設定を受信して送信します。 |
| `route=blocked` | `seen88` と `seen85` が両方0、`target=-1`（未登録）または `-2`（不一致）、`ch2=1`、購読解除、互換送信OFFのいずれかを確認します。 |
| 送信経路あり、`ready=0` | `STATUS` の `source=1`、`selected=-1`（自動）、glassesの `touch=1` を確認します。 |
| `queued=1`、`G2_TX ... opcode=61 ... rc=0` | 操作通知をNimBLEが受け付けました。眼鏡の反応と合わせて判定します。 |
| `G2_TX` の `rc` が非ゼロ | 再試行後の値、`TX_FAILED`、`TX_TIMEOUT` も確認します。 |

`ch1` は実際の通知購読状態、`cccd_seen` は今回の接続でchannel 1の購読イベントを観測したか、
`enabled` は互換送信の設定です。操作の無効化（`touch=0`）と購読解除は別々に扱います。
`ready` は操作の送信条件を示し、タッチパネルの待機状態やG2での受信までは示しません。

## 詳細な比較試験

詳細ログと切り替えコマンドが必要な場合だけ、ESP-IDF 5.5.1で次のようにビルドします。

```sh
idf.py -B build/g2diag -D SDKCONFIG=build/g2diag/sdkconfig -DIDF_TARGET=esp32s3 -DR1_G2_DIAG=ON build
idf.py -B build/g2diag -p /dev/ttyACM0 flash monitor
```

ポートは実機に合わせて変更してください。起動時には互換送信が有効です。

1. `diag` で `route=compat ready=1` を確認し、`d` を試します。
2. `diag off` → `d` で `route=blocked`、`queued=0` を確認します。
3. `diag on` → `d` で再度操作を試します。対象の接続には電池・装着状態も再送します。

各操作の前に同じ画面に戻します。途中で再接続や購読が発生した場合は分けて記録してください。
`route=subscribed` ではON/OFFの両方で通常送信します。設定は再起動でONに戻ります。

`G2_NOTIFY_TX` はNimBLEの送信イベントです。`status=0` でもG2での操作完了は保証されません。
ログを共有する場合は `G2_ROUTE`、`G2_CCCD`、`TOUCH type=`、`G2_TX`、`G2_NOTIFY_TX`、
エラー行と実際のG2の反応を記録し、BLEアドレスや設定データを伏せてください。
