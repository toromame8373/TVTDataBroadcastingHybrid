# TVTDataBroadcastingHybrid

[otya128/TVTDataBroadcastingWV2](https://github.com/otya128/TVTDataBroadcastingWV2) を基に、**ハイブリッドキャスト（放送通信連携HTML5アプリ）** と **BS4K（新4K）のデータ放送** の表示に対応させた TVTest 用データ放送プラグインのフォークです。

従来の BML データ放送（地上デジタル／BS／CS）に加えて、以下に対応します。

- **ハイブリッドキャスト（ARIBフェーズ0運用）**
  - BML から `startReceivingAIT` / `getReceivedAIT` / `startAITControlledApp` でXML-AITを取得し、HTML5アプリケーションを起動
  - TSで伝送されるAIT（`table_id` 0x74）による起動
  - 放送映像オブジェクト（`<object>`）の映像プレーン合成、リモコンキー、EIT・イベントメッセージ、NVRAM/Greg の共有など
- **BS4K（高度BSデジタル）データ放送（ARIB-HTML5 / MMT）**
  - MH-AIT とデータ伝送（DDMT/DAMT）で配信される HTML5 アプリケーションの表示
  - 受信には BS4K の MMT/TLV を扱える BonDriver が必要です（[BS4Kについて](#bs4k)参照）

これらの HTML5 アプリケーションは、BML とは別の 2 枚目の WebView2 を映像の上に重ねて提示します。BML の表示処理には引き続き [web-bml](https://github.com/otya128/web-bml) を使用します。

## 謝辞・基にしたプロジェクト

- [otya128/TVTDataBroadcastingWV2](https://github.com/otya128/TVTDataBroadcastingWV2) — 本プラグインのベース
- [otya128/web-bml](https://github.com/otya128/web-bml) — BML ブラウザ（本リポジトリではフォークをサブモジュールとして使用）
- [nekohkr/dantto4k](https://github.com/nekohkr/dantto4k) — BS4K データ放送の取り出しに使用。`DB4K_*` エクスポートを追加したフォーク（[SomeDena786/dantto4k `bs4k-databroadcast` ブランチ](https://github.com/SomeDena786/dantto4k/tree/bs4k-databroadcast)）を使います

## 動作環境

* TVTest 0.9.0 正式版以上
* Windows 10 以上
* WebView2 ランタイム（最低 89.0.774.44 以上）
    * 未インストールの場合は [WebView2 配布ページ](https://developer.microsoft.com/microsoft-edge/webview2/) からインストール
* Visual C++ 2015-2022 ランタイム

映像レンダラは EVR / madVR / MPC Video Renderer などで動作します。

## ビルド

### 1. 取得

web-bml はサブモジュールです。`--recursive` を付けてクローンしてください。

```sh
git clone --recursive https://github.com/SomeDena786/TVTDataBroadcastingHybrid.git
```

### 2. web-bml のビルド

```sh
cd web-bml
npm ci
npx tsc
cd ..
```

### 3. フロントエンド（BML/HTML5ランタイム）のビルド

```sh
cd browser
npm ci
npm run build
cd ..
```

`browser/dist/` に `TVTDataBroadcastingHybrid.js`（BML ブラウザ）と `aribhtml5_runtime.js`（HTML5アプリに注入する受信機エミュレーションランタイム）が出力されます。

### 4. プラグイン（ネイティブ）のビルド

`TVTDataBroadcastingHybrid.sln` を Visual Studio 2022 で開き、NuGet パッケージ（WebView2 SDK など）を復元して Release / x64 でビルドします。

### 5. 配置

TVTest の `Plugins` フォルダに以下を配置します。

```
Plugins/
  TVTDataBroadcastingHybrid.tvtp
  TVTDataBroadcastingHybrid.ini            （任意。設定）
  TVTDataBroadcastingHybrid/
    resources/
      TVTDataBroadcastingHybrid.html
      dist/
        TVTDataBroadcastingHybrid.js
        aribhtml5_runtime.js
        （web-bml 用フォント .woff2）
        local-square.ttf       （任意。ローカルフォント・角ゴシック）
        local-round.ttf        （任意。ローカルフォント・丸ゴシック）
        local-bold-round.ttf   （任意。ローカルフォント・太丸ゴシック）
```

フォント（丸ゴシック等）が必要な場合は、BML の表示用に woff2 を `resources/dist/` に置いてください。

手元の TTF フォントを使いたい場合は、`resources/dist/` に `local-square.ttf`（角ゴシック）、`local-round.ttf`（丸ゴシック）、`local-bold-round.ttf`（太丸ゴシック）の名前で置くだけで、BML 表示・字幕・HTML5 アプリに優先して使われます。HTML5 アプリ側では角／丸／太丸に加え、serif は丸ゴシック系、monospace は角ゴシック系へ寄せます。置いていない書体は従来の woff2 フォント、次にシステムフォントへ自動で落ちるため、3点すべてを揃える必要はありません。フォントファイル自体は同梱していません。

## 使い方

TVTest 起動時には無効になっているため、右クリックメニューやサイドバーからプラグインを有効にしてください。有効にしたタイミングで WebView2 が起動します。

キー割り当て、パネル、サイドバー、ステータスバーの設定は TVTest の設定で行えます。ステータスバーの項目には、読み込み中の BML／HTML5 文書が表示されます。

### 設定（`Plugins/TVTDataBroadcastingHybrid.ini`）

```ini
[TVTDataBroadcastingHybrid]
; 通信（ハイブリッドキャスト含む）を有効化
EnableNetwork=1
; ハイブリッドキャスト（放送通信連携HTML5）を有効化
EnableHybridcast=1
```

主な設定キー:

| キー | 説明 |
|---|---|
| `EnableNetwork` | 通信コンテンツを有効化（ハイブリッドキャストに必須） |
| `EnableHybridcast` | ハイブリッドキャスト／ARIB-HTML5 の起動を有効化 |
| `AutoStartBroadcastAIT` | TSで伝送されるAIT(0x74)のAUTOSTARTを自動起動 |
| `Html5UserAgent` / `Html5UserAgentBS4K` | HTML5アプリに送るUser-Agent（全体を上書き） |
| `Html5UserAgentFormat` | 既定User-Agentの組み立て形式。`standard`（既定、ブラウザ既定の末尾に追加）／`detailed`（放送サービス情報と受信機情報を括弧内にまとめる）／`token`（製品トークンを先頭に置く）／`legacy`（製品トークンの後ろにブラウザ既定を続ける） |
| `FontAssignmentMode` | フォント割り当て。`split`（既定、丸ゴシック系と角ゴシック系を使い分ける）／`shared`（丸ゴシック系の1書体を共通で使う。太字のウェイトは保持）／`pair`（角ゴシックは別、丸と太丸は丸ゴシック1ファイルを共用） |
| `Html5KeyCodes` / `Html5KeySetValues` | リモコンキーコードの上書き |
| `BroadcastObjectTypes` | 放送映像objectとして扱うMIMEタイプ |
| `Html5Debug` | 1でHTML5エンジンのDevToolsとログを有効化 |
| `SaveBmlFiles` | 1でデータカルーセルのモジュール（BML文書・画像等）をファイル保存（既定0=無効）。サービス名・日時・PID・downloadId・moduleId・版付きの名前で保存し、同じ内容は重複保存しません |
| `SaveBmlDirectory` | BMLファイルの保存先（未設定時はプラグインフォルダ内の `bml`） |
| `SaveBmlMaxFiles` | 保存ファイル数の上限（既定2000）。超えた分は古い順に削除 |
| `SaveBmlMaxTotalMB` | 保存合計容量の上限MB（既定256）。超えた分は古い順に削除 |
| `BmlRenderer` | BMLレンダラー。`webview`（既定、WebView2）／`native`（自前レンダラー第1段階基盤: QuickJS-NG+Direct2Dオーバーレイを初期化。CSSカスケード/レイアウト/ペイント本体は未実装のためBML描画は当面WebView2経路。初期化失敗時はWebView2へフォールバック） |
| `Html5MakerId` / `Html5ModelName` / `Html5BrowserVersion` | 受信機情報と既定User-Agentの組み立てに使う値 |
| `Html5RefusedKeys` | HTML5アプリへ渡さないキー名（カンマ区切り。例: `VK_RED,VK_BLUE`） |
| `Html5EventMask` | イベント購読マスク（1=即時、2=NPT、4=ESイベント） |
| `CompanionPort` | 外部端末連携の待ち受けポート（0=無効、既定） |
| `CompanionBindAddress` | 外部端末連携の待ち受けアドレス（既定 `127.0.0.1`） |
| `CompanionToken` | 外部端末連携の認証トークン（ループバック以外では必須） |
| `CompanionDiscovery` | 1で外部端末向けの発見応答を有効化 |
| `CompanionAdvertiseAddress` | 発見応答で知らせるアドレス（未設定時は実アドレスを自動解決） |
| `ProxyIgnoreCertificateErrors` | 1でBML通信プロキシの証明書検証を無効化（既定0=検証あり。自己署名等で必要な場合のみ） |
| `ProxyBroadcastRootCert` | 放送系プライベートルート証明書による検証（既定1）。TLSが不明なCA（INVALID_CA）のみで失敗した場合、サーバー証明書チェーンを公式公開のルート／中間CA証明書（Cybertrust Japan Private Root／Private CA G1）で検証し、ホスト名・有効期限・用途も確認できた場合だけ、不明CAエラーのみ無視して1回再試行します。0で無効化 |
| `Html5ServiceVersion` | User-Agentのサービス版数（未設定時は従来互換の値） |
| `BmlUserAgent` / `AitUserAgent` | BML双方向通信／XML-AIT取得のUser-Agent上書き（空=既定の組み立て） |
| `BmlAccept` / `AitAccept` | BML双方向通信／XML-AIT取得のAccept上書き（空=既定） |
| `Db4kPendingTimeoutMs` | BS4Kファイル未受信時の待ち時間（既定5000ms、上限15000ms） |
| `DeviceIdentifier` | 種別ごとの識別子フォールバック（例: `5:0123456789ab`。16進・先行ゼロ可。実カード優先） |
| `CardID` | カードIDのフォールバック（実カードが読めた場合は実カード優先） |
| `ChannelBanner` | 1で選局時にチャンネルバナー（サービス名・番組名・時間帯・ジャンル・進捗・信号状態）を表示 |
| `ChannelBannerTimeoutMs` | チャンネルバナーの表示時間（既定5000ms） |
| `ReceiverSnapshot` | 0で受信機スナップショット（番組・信号・EPGキャッシュ）更新を無効化（既定1、切り分け用） |
| `ReservationCheck` | 0で予約チェック（追随・EDCB渡し・実行判定）を無効化（既定1、切り分け用） |
| `EpgDataButtonAction` | 番組表コマンドの動作。`info`（既定、案内カード表示。放送中の現在サービスではデータ放送も開く）／`tune`（選局してデータ放送を開く） |
| `StreamingLinkTemplates` | 配信・検索リンクのテンプレート。`ラベル|https://example.invalid/search?q={title}` を `;` 区切りで複数指定可。https以外と `{title}` の無いものは無効 |
| `RecordingDirectory` | 録画一覧表示の対象フォルダ（`.ts` / `.m2ts` / `.mp4` / `.mkv` を新しい順に表示。削除はしない） |
| `RecordingCleanupThresholdGB` | 空き容量がこのGB数を下回ったら、古い録画を削除候補として提示する（0=無効、既定。実際の削除は行わない） |
| `EpgUserAgent` | EPG用途User-Agentの全体上書き（空=既定の組み立て。プラグインが公開する値で、TVTest本体のEPG取得には適用されません） |
| `ReservationFollowChanges` | 1（既定）で既存予約を開始・長さの変更に追随させる（延長上限は元の長さ+2時間。0で無効。新規の自動予約はしません） |
| `CaptionLanguage` | 字幕の優先言語（既定 `ja`。TTML字幕で言語選択に使います） |
| `CaptionAudioMode` | 音声の標準選択。`main`（既定）／`sub`／`main-sub`。明示した場合のみ番組ごとに音声選択を適用します |
| `AudioGuide` | 1で案内表示・字幕変化を音声読み上げ（既定0） |
| `AccessibilityCaptionScale` | 字幕の拡大率％（既定100、50〜200） |
| `AccessibilityHighContrast` | 1で字幕・案内表示を高コントラスト化（既定0） |
| `SdttNotice` | 1（既定）で放送波ダウンロード通知（SDTT）受信時に通知表示（ダウンロードは実行しません。0で無効） |
| `CsBoardEnabled` | 1（既定）でCSボード等のお知らせを受け付ける（0で投入を拒否） |
| `CsBoardAutoDisplay` | 1（既定）で自動表示指定のお知らせを受信時にオーバーレイ表示 |
| `CsBoardRetentionDays` | お知らせの保持日数（既定30日。0で期限なし） |
| `CsBoardLimit` | お知らせの保持件数上限（既定100件、最大500件） |
| `CsBoardTimeoutMs` | CSボード一覧・自動表示の表示時間（既定15000ms、1000〜120000ms） |
| `RecordingBackend` | 録画予約の渡し先。`edcb`（既定、EDCBへ渡してチューナー管理・録画実行はEDCB側）／`internal`（従来どおり開始時刻にTVTest録画を開始） |
| `EdcbHost` / `EdcbPort` | EDCB（EpgTimerSrv）の接続先（既定 `127.0.0.1` / `4510`）。EDCB側でネットワーク接続許可とアクセス制御の許可が必要です |
| `EdcbTimeoutMs` | EDCB接続・応答のタイムアウト（既定15000ms、1000〜120000ms） |
| `EdcbFallbackToInternal` | 1で、EDCBへ渡せないまま開始時刻になった録画予約を内部録画で代替（既定0=切り替えず失敗としてログに残す） |

### ハイブリッドキャストについて

ハイブリッドキャストのアプリケーションは、放送局のサーバーと通信して提示されます。アプリケーションによっては、実機の受信機と同様に **B-CAS カードのカードID** を参照し、放送局のサーバーで契約状態などを確認します。本プラグインは、挿入されているカードのIDを標準のスマートカード API で読み取り、受信機として `getIRDID(種別)` / `getDeviceIdentifier(種別)` で返します（種別はカードが報告する CA_system_id。実機と同じ動作です）。内蔵チップ型の識別子は PC/SC 経由では読めないため、その場合は `DeviceIdentifier` ini が代替になります。カードの挿抜は約2秒間隔で確認します。契約の確認は放送局側の仕組みに従います。

### 視聴・録画予約と外部端末連携

HTML5アプリケーションからの視聴予約・録画予約（シリーズ予約含む）と、外部端末連携の時刻指定録画予約はプラグイン側に保存されます。視聴予約は開始時刻になると選局します。録画予約は既定（`RecordingBackend=edcb`）で、開始を待たず確定した時点でEDCB（EpgTimerSrv）へ渡し、チューナー管理と録画実行はEDCB側のバックグラウンドに任せます。TVTest側では録画のために選局も録画開始もしません。シリーズ録画予約は次回放送が確定するたびにその回をEDCBへ渡し、渡し済みの回は二重登録しません。EDCB側の既定予約設定（録画フォルダ・マージン等）がそのまま使われます。

EDCBへ渡せなかった録画予約は、勝手に内部録画へ切り替えず、予約一覧に `[EDCB失敗]` と表示され、理由がログと予約一覧API（`edcbStatus` / `edcbError`）に残ります。開始が近づくまでは間隔を空けて再試行します。`EdcbFallbackToInternal=1` を明示した場合だけ、渡せないまま開始時刻になった予約を内部録画で代替します。`RecordingBackend=internal` の場合は従来どおり開始時刻に選局してTVTestの録画を開始します。渡した後に開始・長さが変わった予約は二重登録を避けて自動では渡し直さず、予約一覧に `[EDCB要確認]` と表示します（EDCB側は旧時刻のままです）。

予約はプラグインディレクトリの `reservations.json` に保存されます。シリーズ予約は実行後も次回放送を探す状態で残り、開始時刻が取れない単発予約は実行不能として扱います。長さ不明の録画は上限3時間として扱います。時間帯が重なる録画予約は競合として扱います。なお、EDCBへ渡す処理はプラグイン有効時に動くため、予約登録後にプラグインを無効化したまま開始時刻を迎えた場合は渡されません。一度EDCBへ渡した後は、TVTestを閉じてもEDCB側で録画されます。

外部端末連携は既定で無効です。`CompanionPort` を設定すると、状態取得（`GET /companion/status`）、メッセージ送信（`POST /companion/message`）、WebSocket（`/companion/ws`、Ping/Pong対応）、DIAL 形式の発見（SSDP 応答と NOTIFY、`GET /companion/description.xml` の `Application-URL`、`GET /apps`、`POST /apps/...` での起動）を受け付けます。description.xml と /apps 一覧はトークンなしで取得でき、それ以外はトークン認証の対象です。IPv6 アドレス指定は未対応で、指定時はエラーログを出して開始しません。メッセージは `{"type":"launch","url":"https://..."}`、`{"type":"tune",...}`、`{"type":"key","name":"VK_ENTER"}` のほか、任意の `type` をHTML5アプリケーションへ中継します。ループバック以外で待ち受ける場合は `CompanionToken` が必須で、`Authorization: Bearer <token>` または `X-Companion-Token` ヘッダーで認証します。

### 番組表・バナー・視聴履歴・信号状態

テレビ受信機の内蔵機能に相当する表示・連携を、放送SIとTVTestのEPG情報の範囲で持ち込んでいます。外部の番組メタデータサービスには依存しません。

- **番組表からの案内表示**: 番組表の番組に対するコマンド「データ放送・番組案内を表示」を登録します（番組表のダブルクリックやキー割り当てに設定できます）。右クリックメニューにも「データ放送・番組案内を表示」「選局してデータ放送を表示」が追加されます。放送中の番組では連動データ放送を開き、あわせて番組名・時間帯・ジャンル・概要・配信リンクの案内カードを表示します。放送前・終了後の番組では案内カードのみ表示します。プラグインが無効な状態から実行した場合は有効化しますが、WebView生成が間に合わない初回は案内カードが出ないことがあります。
- **チャンネルバナー**: コマンド「チャンネルバナー表示」でいつでも表示でき、`ChannelBanner=1` で選局時にも自動表示します。キー操作で消えます。
- **視聴履歴**: 選局したサービスを `viewing-history.json` に最大50件記録します（視聴回数付き）。「すべて削除」の対象です。
- **番組検索・信号状態**: 外部端末連携のAPIで取得できます（下記）。検索対象は現在サービスのEPGで、キーワードは空白区切りのAND、カタカナ／ひらがなの揺れを吸収します。
- **配信リンク**: `StreamingLinkTemplates` を設定すると、案内カードと番組APIにリンクが出ます。クリックすると既定ブラウザで開くだけで、配信サービスとの連携や契約確認は行いません。
- **番組の付加情報**: 案内カードとチャンネルバナーに、字幕・二ヶ国語・主+副・ステレオ・5.1ch・マルチ音声・マルチ映像・関連番組・無料／有料のバッジと、TVTestが保持する局ロゴ（取得できる場合）を表示します。案内カードには拡張テキストから抽出した出演者も出ます。
- **おすすめ番組**: コマンド「おすすめ番組表示」で、視聴履歴のサービス傾向と予約済み番組のジャンル傾向から生成したおすすめを現在サービスのEPGから表示します。外部データは使いません。案内カードにもおすすめが併記されます。
- **一覧表示**: コマンド「視聴履歴表示」「予約一覧表示」「録画一覧表示」でそれぞれの一覧を画面に表示します。録画一覧は `RecordingDirectory` 設定時のみで、削除は行いません（残量低下時は削除候補の提示のみ）。
- **CSボード**: コマンド「CSボード表示」で、CSボード・受信機メッセージ・放送メールのお知らせ一覧（未読印付き）を表示します。一覧を開くと既読になります。お知らせは `notices.json` に保持され（保持日数・件数はiniで変更可）、「すべて削除」の対象です。自動表示指定のお知らせは受信時にオーバーレイ表示します（`CsBoardAutoDisplay=0` で無効）。

外部端末連携の追加API（いずれもトークン認証の対象）:

| パス | 内容 |
|---|---|
| `GET /companion/program` | 現在／次の番組（ジャンル・時間帯含む）と配信リンク |
| `GET /companion/signal` | 信号レベル（dB）・ビットレート・エラー／ドロップ数と分類（良好／普通／弱い） |
| `GET /companion/history` | 視聴履歴 |
| `GET /companion/search?q=キーワード&genre=ジャンル番号` | 現在サービスのEPG検索（`genre` は大分類0〜15、省略可。拡張テキストも検索対象） |
| `GET /companion/recommendations` | おすすめ番組（視聴履歴・予約傾向から生成、現在サービス分） |
| `GET /companion/reservations` | 視聴・録画予約の一覧（番組名が引ける場合は付与。録画予約には `recordingBackend` と `edcbStatus`（`pending` / `dispatched` / `failed` / `stale` / `awaiting-next`）・`edcbError` を付与） |
| `GET /companion/recordings` | 録画ファイル一覧・空き容量・削除候補（`RecordingDirectory` 設定時） |
| `GET /companion/favorites` | TVTestのお気に入りチャンネル一覧 |
| `GET /companion/recordings/thumbnail?name=ファイル名` | 録画と同名のサムネイル画像（`.thumb.jpg` 等。無ければ404） |
| `POST /companion/reservations/timed` | 時刻指定予約の登録（番組に紐付かない視聴・録画予約。録画は既定でEDCBへ渡され、応答に `recordingBackend` を含む） |
| `GET /companion/notices` | CSボード等のお知らせ一覧と未読数 |
| `POST /companion/notices` | お知らせの投入（`kind`: `cs-board` / `receiver` / `broadcast-mail`、`title` / `body`、`displayMode`: `auto` / `manual`、任意で `id` / `source` / `receivedAtUnixMillis`。同じ `id` は重複として扱う） |
| `POST /companion/notices/read` | お知らせを既読にする（`ids` 配列で指定、省略・空で全件） |

番組情報と信号状態はプラグイン有効化中のタイマーで更新されるスナップショットです（映像解像度・音声情報・録画状態・EPG取得状況・字幕／音声ストリーム有無・局ロゴ利用可否も含みます）。EPGキャッシュは選局時と60秒ごとに更新します。番組情報には拡張テキスト・音声／映像構成・関連番組（イベントグループ）・無料／有料区分も含まれます。

### 予約追随・時刻指定予約・字幕設定・更新通知

- **予約の追随**: 既存の番組予約は、EPGで開始時刻・長さが変わった場合に追随します（`ReservationFollowChanges=0` で無効。延長の上限は元の長さ+2時間で、新しい予約を勝手に作ることはありません）。シリーズ予約と時刻指定予約は対象外です。
- **時刻指定予約**: 番組に紐付かない予約を外部端末連携APIで登録できます。開始時刻になると選局し、録画指定では指定した長さだけ録画します。
- **字幕言語・音声**: `CaptionLanguage` はTTML字幕の言語選択に使います。PES字幕の言語選択は描画側に口が無いため設定保持までです。`CaptionAudioMode` を明示すると、主／副／主+副の音声選択を番組ごとに適用します。
- **外字**: 字幕表示では既知の番組記号・天気記号の外字をUnicode記号へ変換します。対応が確実な範囲のみで、変換できない文字はそのまま残ります。
- **DRCS**: グリフキャッシュの保存基盤（保存先確保・「すべて削除」対象・ブラウザ側LRUキャッシュ）を用意しています。実グリフの供給経路は未接続です。
- **更新通知**: SDTTセクションを受信したら通知を表示します。ダウンロードや更新の実行は行いません。
- **音声ガイド**: `AudioGuide=1` で案内カードと字幕変化を読み上げます。字幕拡大と高コントラストも設定できます。

### CSボードの受け取り経路について

CSボード・受信機メッセージ・放送メールの本文は、カード/CAS側で処理された結果として扱います。本プラグインはTS内のEMMセクション自体を解釈せず、鍵や復号にも触れません。そのため、放送波から直接本文を取り出す経路は未接続で、現状は外部（CAS側の処理結果を持つ側）から `POST /companion/notices` で投入されたお知らせの保持・既読管理・一覧表示・自動表示までを担当します。

### BS4K

BS4K（新4K）のデータ放送を表示するには、MMT/TLV を扱える BonDriver が必要です。本プラグインは dantto4k のフォーク（[SomeDena786/dantto4k `bs4k-databroadcast` ブランチ](https://github.com/SomeDena786/dantto4k/tree/bs4k-databroadcast)。`DB4K_*` エクスポートを追加したもの）から、`GetModuleHandle` 経由でデータ放送のファイルと MH-AIT を取得します。このフォークをビルドした `BonDriver_dantto4k.dll` を TVTest が読み込んだ状態で BS4K を選局してください。

## ライセンス

MIT License（[LICENSE](LICENSE)）。Copyright (c) 2022 otya ほかコントリビュータ。

BML自前レンダラー基盤に QuickJS-NG v0.19.0（MIT、`TVTDataBroadcastingHybrid/thirdparty/quickjs/`、LICENSE同梱）を amalgam 形式で組み込んでいます。

放送系プライベートルート検証に使うルート／中間CA証明書（Cybertrust Japan Private Root／Cybertrust Japan Private CA G1）は、サイバートラスト公式リポジトリ（https://www.cybertrust.ne.jp/pvt/ ）で公開ダウンロードされている公開CA証明書で、同ページが「クライアント環境にあらかじめ登録する必要があります」と案内しているものです。秘密鍵は含みません。同梱はその登録に相当します。失効確認はキャッシュのみ（ネットワーク取得なし）で、失効状態不明は許容します。このCAは設計上SHA-1署名のため、弱い署名であること自体は許容し、チェーンの署名検証・有効期限・ホスト名・用途・ルートのサムプリント一致を必須とします。

### 既定動作の変更点（監査修正）

- BML通信プロキシの証明書検証が既定で有効になりました。自己署名・不正証明書のサーバーは `ProxyIgnoreCertificateErrors=1` がないと失敗します。
- BML双方向通信とXML-AIT取得にUser-AgentとARIB系Acceptが付くようになりました。クエリ文字列も送られます。
- User-Agentの既定値が変わりました。BS4Kの解像度フィールドは `4K,4K`、メーカーID既定は6桁16進の `000000`（短い値はゼロ埋め）、token/legacy形式の末尾フィールドは `0001;0001` です。User-Agentは用途（Hybridcast/BS4K）ごとに再設定されるため、切り替えと上書きが効きます。
- 境界（managed URL）の判定が厳格になりました。パスはセグメント境界、ポートは一致必須、サブドメインは `*.example.jp` の明示表記のみ許可し、境界記述子が無いアプリは全権限ではなく境界外として扱います。SPA内遷移でも権限を再評価します。
- `window.__aribHtml5` の config/rpc 公開をやめました（デバッグ時のキー送信のみ）。設定情報はページ側に残しません。
- AUTOSTARTの手動終了後は同じAIT/URLで自動再起動しません。DESTROY/PRESENT/URL変更でも切り替わります。
- BS4K字幕は基本的なARIB-TTML（p/span、begin/end/dur、テキスト）の描画に対応しました。ルビ・外字・レイアウト等の高度な指定は未対応です。
- 保存ファイル（ストレージ・予約）はアトミックに書き、破損時は退避して警告します。証明書領域はキー名ではなく明示領域で分けます。「すべて削除」はHTML5ストレージ・予約・Greg・UDNも対象で、WebView2プロファイルは無効化時に削除します。
- 拒否キー（`Html5RefusedKeys`）はアプリへ渡さないだけで、数字選局・dボタン復帰などの受信機側動作は行います。
