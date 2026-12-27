// リムライト サンプルシェーダー
//
// リムライト = 物体の輪郭（リム）を光らせる表現。
// 法線 N と視線方向 V の内積は、カメラに正対する面で 1、輪郭で 0 に近づく。
// そこで (1 - dot(N, V)) を累乗すると「輪郭だけ明るい」値が得られる。

static const int RIM_OFF         = 0; // リムライトなし
static const int RIM_FRESNEL     = 1; // 輪郭全体を均一に光らせる
static const int RIM_DIRECTIONAL = 2; // 背後のライトが当たる側の輪郭だけ光らせる
static const int RIM_ONLY        = 3; // リム成分だけを表示（確認用）

// C++ 側の SceneConstants と同じ並びにすること
cbuffer SceneConstants : register(b0)
{
    row_major float4x4 g_viewProj;
    float3 g_cameraPos;
    float  g_rimPower;      // 大きいほど輪郭の光が細くなる
    float3 g_rimColor;
    float  g_rimIntensity;  // リムライトの明るさ
    float3 g_toKeyLight;    // 主光源へ向かう方向（正規化済み）
    int    g_rimMode;
    float3 g_toRimLight;    // リム用ライトへ向かう方向（正規化済み）
    float  g_pad0;
};

// C++ 側の ObjectConstants と同じ並びにすること
cbuffer ObjectConstants : register(b1)
{
    row_major float4x4 g_world; // 回転・平行移動・均等スケールのみを想定
    float3 g_baseColor;
    float  g_pad1;
};

struct VSInput
{
    float3 position : POSITION;
    float3 normal   : NORMAL;
};

struct PSInput
{
    float4 position : SV_POSITION;
    float3 worldPos : TEXCOORD0;
    float3 normal   : TEXCOORD1;
};

PSInput VSMain(VSInput input)
{
    PSInput output;
    float4 worldPos = mul(float4(input.position, 1.0f), g_world);
    output.position = mul(worldPos, g_viewProj);
    output.worldPos = worldPos.xyz;
    output.normal   = mul(input.normal, (float3x3)g_world);
    return output;
}

// リムライトの計算（このサンプルの本題）
float3 ComputeRimLight(float3 N, float3 V)
{
    if (g_rimMode == RIM_OFF)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    // 1. 輪郭に近いほど 1 になる値を作る
    float rim = 1.0f - saturate(dot(N, V));

    // 2. 累乗して光る幅を絞る
    rim = pow(rim, g_rimPower);

    // 3. ライトの向きを考慮し、光が当たる側の輪郭だけを残す
    if (g_rimMode == RIM_DIRECTIONAL)
    {
        rim *= saturate(dot(N, g_toRimLight));
    }

    return g_rimColor * (rim * g_rimIntensity);
}

float4 PSMain(PSInput input) : SV_TARGET
{
    float3 N = normalize(input.normal); // 補間で長さが変わるため再度正規化する
    float3 V = normalize(g_cameraPos - input.worldPos);
    float3 rim = ComputeRimLight(N, V);

    if (g_rimMode == RIM_ONLY)
    {
        return float4(rim, 1.0f);
    }

    // 通常のライティング（環境光 + ランバート拡散 + Blinn-Phong 鏡面反射）
    float3 L = g_toKeyLight;
    float3 H = normalize(L + V);
    float  NdotL    = saturate(dot(N, L));
    float3 ambient  = g_baseColor * 0.04f;
    float3 diffuse  = g_baseColor * NdotL * 0.6f;
    float  specular = (NdotL > 0.0f) ? pow(saturate(dot(N, H)), 48.0f) * 0.25f : 0.0f;

    // リムライトは最後に加算する
    return float4(ambient + diffuse + specular + rim, 1.0f);
}
