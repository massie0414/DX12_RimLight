# DX12_RimLight

DirectX 12 によるリムライト（輪郭光）のサンプルです。3D キャラクター（勇者）の輪郭を光らせます。外部ライブラリは使っていません。

## 必要なもの

- Windows 10 / 11
- Visual Studio 2022 以降（「C++ によるデスクトップ開発」ワークロード。CMake と Windows SDK を含む）

## ビルドと実行

Visual Studio の「フォルダーを開く」でこのフォルダーを開くか、
「Developer PowerShell for VS」で次を実行します。

```powershell
cmake -S . -B build
cmake --build build --config Release
.\build\Release\DX12_RimLight.exe
```

## 操作

| キー | 動作 |
| --- | --- |
| `1` | リムライトなし |
| `2` | フレネル型（輪郭全体が光る） |
| `3` | 指向性（背後のライトが当たる側の輪郭だけ光る） |
| `4` | リム成分のみ表示 |
| `↑` / `↓` | 指数（大きいほど光が細い） |
| `→` / `←` | 強さ |
| `C` | リムの色を切り替え |
| `M` | 動きを切り替え（待機 → 手を振る → 歩く） |
| `F` | 顔のアップ / 全身 |
| `Space` | 回転の停止 / 再開 |
| 左ドラッグ / ホイール | カメラの回転 / ズーム |
| `Esc` | 終了 |

現在の設定値はタイトルバーに表示されます。

## リムライトの仕組み

```hlsl
float rim = 1.0 - saturate(dot(N, V)); // 輪郭ほど 1 に近づく
rim = pow(rim, rimPower);              // 光る幅を絞る
rim *= saturate(dot(N, toRimLight));   // 指向性モードのみ
color += rimColor * rim * rimIntensity;
```

実装は [shaders/RimLight.hlsl](shaders/RimLight.hlsl) の `ComputeRimLight` にあります。
シェーダーは起動時にコンパイルされます。

リムの計算には、法線マップを適用する前のなめらかな法線を使っています。細かい凹凸に反応して光が散らばるのを防ぐためです。

なお、`dot(N, V)` を使う方式は曲面向きです。箱のような平らな面では、面全体が一様に光ることがあります。

## 構成

- `src/main.cpp` : ウィンドウ、DirectX 12 の初期化、モデルの転送、描画
- `src/Glb.h` : 3D モデル（GLB）の読み込み
- `src/Animation.h` : 動きの再生と切り替え
- `shaders/RimLight.hlsl` : 頂点 / ピクセルシェーダー
- `assets/hero.glb` : 勇者のモデル（ボーン 35 本、動き 3 種類）

モデルと `Glb.h`、`Animation.h` は [DX12_Hero](https://github.com/massie0414/DX12_Hero) のものです。
