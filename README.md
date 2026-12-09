# q-log

A [LeviLamina](https://github.com/LiteLDev/LeviLamina) client mod for Minecraft Bedrock (Windows) that makes Molang's `query.log` (`q.log`) and `query.debug_output` actually log.

Molangの `q.log` は製品版のゲームでは何も出力しません。これをログに出るようにするLeviLamina Client用modです。

![q.logとq.debug_outputの出力がゲーム内のコンテンツログとLeviLaminaのコンソールに出ている様子](docs/screenshot.jpg)

## `q.log` と `q.debug_output` について

どちらも公式のMolangドキュメントには載っていないクエリです。以下は、1.26.51のクライアントに登録されている内容と、実際に動かした結果です。

| | `query.log` | `query.debug_output` |
| --- | --- | --- |
| ゲーム内の説明文 | debug log a value to the content log | debug log a value to the output debug window for builds that have one |
| 引数 | 1個（必須） | 1個（必須） |
| 戻り値 | 数値 | 数値 |

- 引数を評価し、その値をそのまま返します。式の値を変えないので、`variable.x = q.log(...)` のように既存の式の途中に挟めます。`q.log(...);` と単独の文にしても使えます。
- 説明文のとおり、本来の出力先は `query.log` がコンテンツログ、`query.debug_output` がデバッガの出力ウィンドウです。製品版ではどちらもログを出す部分が無く、値を返すだけの同じ関数になっています。
- 引数には数値以外も渡せますが、戻り値は数値として扱われます。文字列を渡すと、戻り値は文字列のハッシュを数値として読んだ意味のない値になります（`q.log('Hello World')` は `-1.1677756e+09` を返しました）。文字列は単独の文で使ってください。
- 引数が定数だけの式は、パース時に計算済みの値になります（`q.log(1 + 2)` の引数は `3`）。`q.log` の呼び出し自体は残り、式が評価されるたびに実行されます。
- 式が評価されるたびに1回出力されます。アニメーションやレンダーコントローラーの式なら毎フレームです。

このmodを入れると、`query.debug_output` も `query.log` と同じ出力先（LeviLaminaのログとコンテンツログ）に出ます。

## 仕組み

製品版では、`query.log` と `query.debug_output` に登録されている関数は同じスタブで、引数を評価してその値を返すだけです（ログを出す部分がビルド時に取り除かれています）。このmodは次のようにしてスタブを差し替えます。

- `ExpressionNode::registerQueryFunction` をフックし、この2つのクエリが登録されるときに関数を入れ替える
- 入れ替えた関数は引数を評価し、値をログに出してから、元のスタブと同じ値を返す

式の結果は変わらないので、`variable.x = q.log(...)` のように式の途中に挟めます。

ログの出力先は2つあります。

- LeviLaminaのログ（コンソールと `logs/latest.log`）
- ゲームのコンテンツログ（ゲーム側でコンテンツログを有効にしているときだけ）

## 出力例

リソースパックの `pre_animation` に次の3行を足したときの出力です。

```
variable.q_log_test = query.log(query.life_time);
q.log('hello from q.log');
q.debug_output(math.floor(query.life_time));
```

LeviLaminaのログ:

```
[q-log] q.log = 1.1896676  @ minecraft:player.0.persona-... | entity/player.entity.json | ... variable.q_log_test = query.log(query.life_time); q.log('hello from q.log'); q.debug_output(math.floor(query.life_time)) ...
[q-log] q.log = 'hello from q.log'  @ minecraft:player.0.persona-... | entity/player.entity.json | ...
[q-log] q.debug_output = 1  @ minecraft:player.0.persona-... | entity/player.entity.json | ...
```

`@` の後ろはコンテンツログのスコープです。何を描画・更新している最中か、どのファイルの、どのスクリプトを実行しているかが入ります。スクリプトが長いときは、`q.log` などを含む文だけに縮めます。

コンテンツログ（`ContentLog*.txt`）:

```
05:28:29[Molang][inform]-minecraft:player.0.persona-... | entity/player.entity.json | variable.helmet_layer_visible = 1.0;...（スクリプト全体）... | q.log = 0.25266665
```

こちらのスコープはゲームが付けるもので、縮められません。

## 動作環境

- Minecraft Bedrock 1.26.60.05（Windows, GDK）
- LeviLamina 26.60.*

最新のゲームバージョンだけをサポートしています。古いゲームバージョン向けは過去のリリースを使ってください（1.26.51はq-log 0.1.x）。

## インストール

1. LeviLauncherでLeviLamina入りのインスタンスを用意する
2. `q-log.dll` と `manifest.json` を `<instance>/mods/q-log/` に置く
3. 起動すると `mods/q-log/config/config.json` が作られる

コンテンツログにも出したいときは、ゲームの設定（クリエイター）でコンテンツログのファイル出力かGUIを有効にしてください。

## 設定

```jsonc
{
  "version": 1,
  "logQueryLog": true,          // query.log / q.log
  "logDebugOutput": true,       // query.debug_output
  "levilaminaLog": true,        // LeviLaminaのログに出す
  "contentLog": true,           // ゲームのコンテンツログに出す（ゲーム側で有効なときだけ）
  "contentLogLevel": "Inform",  // Verbose / Inform / Warning / Error
  "showScope": true,            // スコープ（@ の後ろ）を付ける
  "maxScopeLength": 200,        // スコープの1要素の最大文字数。0で無制限
  "showActor": true,            // 式を実行しているエンティティの種類を [ ] で付ける
  "flush": true,                // 1行ごとにログファイルへ書き出す（tailで追える）
  "onlyOnChange": false,        // 呼び出し箇所ごとに、値が変わったときだけ出す
  "maxLogsPerSecond": 200,      // 1秒あたりの上限。0で無制限
  "selfTest": false             // 有効化時にテスト用の式をいくつか実行する
}
```

`showScope` から `flush` まではLeviLaminaのログだけに効きます。

アニメーションやレンダーコントローラーの式は毎フレーム実行されます。量が多いときは `onlyOnChange` を `true` にするか、`maxLogsPerSecond` を下げてください。上限を超えた分は捨てられ、捨てた件数が1秒ごとに警告として出ます。

設定ファイルに項目が足りないと読み込みに失敗し、既定値で動きます。そのときはファイルを消して作り直してください。

## 試す

`test/resource_packs/q_log_test` に、テスト用のリソースパックがあります。バニラ1.26.51の `player.entity.json` の `pre_animation` に、次の3行を足したものです。

```
variable.q_log_test = query.log(query.is_sneaking);
q.log('hello from q.log');
q.debug_output(math.floor(query.life_time));
```

置き場所は2通りあります。

- `<instance>/mods/q-log/resource_packs/` に置くと自動で読み込まれます。タイトル画面のプレイヤーモデルでも式が実行されるので、ワールドに入らなくてもログが流れます。
- `development_resource_packs` に置いたときは、グローバルリソースかワールドのリソースパックで有効にしてください。

毎フレーム3行出るので、`onlyOnChange` を `true` にすると、スニークしたときと1秒ごとにだけ出るようになります。

`selfTest` を `true` にすると、起動時に `q.log(1 + 2)` などをゲームのMolangで実行して結果を出します。

## 制限

- 出るのは値だけで、`q.log(...)` の引数の式そのものは出ません。コンパイル後の引数は元のテキストを持っていないためです。代わりにスコープにスクリプトが出ます。
- 文字列は実行時にはハッシュになっています。ゲームがパースした文字列リテラルを覚えておいて元に戻しますが、覚えていないものは `<string hash 0x...>` になります。
- スコープを取る関数にはシンボルが無いので、バイト列で探しています。1.26.60以外では見つからないことがあり、そのときはスコープ無しで出力します。起動時のログに `scope lookup: ok` か `not found` が出ます。
- コンテンツログへの出力はファイル出力で確認しました。GUIでの表示は確認していません。GUIは表示するレベルが設定で決まるので、出ないときは `contentLogLevel` を `Warning` や `Error` にしてみてください。

## ビルド

必要なもの: [xmake](https://xmake.io)、Visual Studio（C++）、LLVM（clang-cl）

```sh
xmake f -y -p windows -a x64 -m release --target_type=client
xmake
```

出力先は `bin/q-log/` です。初回はLeviLaminaのSDKのビルドに時間がかかります。

GitHub Actionsでもビルドしています。

- push・PRのたびに `Build` ワークフローがビルドし、`bin/` をアーティファクトとして保存します。
- `v0.2.0` のようなタグでReleaseを公開すると、`Release` ワークフローがタグからバージョンを取ってビルドし、`q-log-client-windows-x64.zip` をReleaseに添付します。

> パスが長い場所に置くと、xmakeがリポジトリを複製するときにgitがパス長の制限で失敗します。浅い場所に置いてください。
