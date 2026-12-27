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

// ボーン行列（モデルの向きを含む）
cbuffer BoneConstants : register(b1)
{
    row_major float4x4 g_bones[64];
};

Texture2D    g_baseColorTex : register(t0);
Texture2D    g_normalTex    : register(t1);
Texture2D    g_ormTex       : register(t2); // G = 粗さ、B = 金属
SamplerState g_sampler      : register(s0);

struct VSInput
{
    float3 position : POSITION;
    float3 normal   : NORMAL;
    float2 uv       : TEXCOORD;
    uint4  bone     : BONE;
    float4 weight   : WEIGHT;
};

struct PSInput
{
    float4 position : SV_POSITION;
    float3 worldPos : TEXCOORD0;
    float3 normal   : TEXCOORD1;
    float2 uv       : TEXCOORD2;
};

PSInput VSMain(VSInput input)
{
    // 最大 4 本のボーンの動きを重みに応じて混ぜる（スキニング）
    float4x4 world = g_bones[input.bone.x] * input.weight.x
                   + g_bones[input.bone.y] * input.weight.y
                   + g_bones[input.bone.z] * input.weight.z
                   + g_bones[input.bone.w] * input.weight.w;
    world /= max(dot(input.weight, 1.0f), 1e-5f);

    PSInput output;
    float4 worldPos = float4(mul(float4(input.position, 1.0f), world).xyz, 1.0f);
    output.position = mul(worldPos, g_viewProj);
    output.worldPos = worldPos.xyz;
    output.normal   = mul(input.normal, (float3x3)world);
    output.uv       = input.uv;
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

// 法線マップを適用する。接線は位置と UV の画面上の変化量から求める。
float3 ApplyNormalMap(float3 N, float3 worldPos, float2 uv)
{
    float3 dp1 = ddx(worldPos), dp2 = ddy(worldPos);
    float2 du1 = ddx(uv),       du2 = ddy(uv);
    float3 q1 = cross(N, dp1),  q2 = cross(dp2, N);
    float3 T = q2 * du1.x + q1 * du2.x;
    float3 B = q2 * du1.y + q1 * du2.y;
    float  scale = rsqrt(max(max(dot(T, T), dot(B, B)), 1e-20f));
    scale *= dot(cross(dp1, dp2), N) < 0.0f ? -1.0f : 1.0f;

    float3 t = g_normalTex.Sample(g_sampler, uv).xyz * 2.0f - 1.0f;
    return normalize(T * (scale * t.x) - B * (scale * t.y) + N * max(t.z, 0.1f));
}

// 周囲の景色の代わり（上は夜空、下は暗い床）。鎧への映り込みに使う。
float3 Environment(float3 direction, float roughness)
{
    float width = lerp(0.1f, 0.9f, roughness);
    return lerp(float3(0.015f, 0.014f, 0.013f), float3(0.07f, 0.08f, 0.10f), smoothstep(-width, width, direction.y));
}

// 通常のライティング（GGX による主光源 + 簡易的な環境光）
float3 ComputeBaseLighting(float3 N, float3 V, float2 uv)
{
    float3 baseColor = g_baseColorTex.Sample(g_sampler, uv).rgb;
    float2 orm       = g_ormTex.Sample(g_sampler, uv).gb;
    float  roughness = clamp(orm.x, 0.15f, 1.0f);
    float  metallic  = orm.y;

    float3 L = g_toKeyLight;
    float3 H = normalize(L + V);
    float NdotL = saturate(dot(N, L));
    float NdotV = saturate(dot(N, V)) + 1e-4f;
    float NdotH = saturate(dot(N, H));

    float3 F0 = lerp(0.04f, baseColor, metallic);
    float3 F  = F0 + (1.0f - F0) * pow(1.0f - saturate(dot(V, H)), 5.0f);
    float  a2 = pow(roughness, 4.0f);
    float  d  = NdotH * NdotH * (a2 - 1.0f) + 1.0f;
    float  k  = (roughness + 1.0f) * (roughness + 1.0f) / 8.0f;
    float  DG = a2 / (d * d) / (4.0f * (NdotV * (1.0f - k) + k) * (NdotL * (1.0f - k) + k));

    float3 diffuse = baseColor * (1.0f - metallic);
    float3 direct  = (diffuse * (1.0f - F) + DG * F) * NdotL * 0.6f;
    float3 ambient = diffuse * Environment(N, 1.0f) + F0 * Environment(reflect(-V, N), roughness);
    return direct + ambient;
}

float4 PSMain(PSInput input, bool isFront : SV_IsFrontFace) : SV_TARGET
{
    float3 V = normalize(g_cameraPos - input.worldPos);
    float3 N = normalize(input.normal) * (isFront ? 1.0f : -1.0f); // 裏面（マントの内側など）は法線を反転する

    // リムには法線マップ適用前のなめらかな法線を使う。
    // 細かい凹凸に反応して光が散らばるのを防ぎ、輪郭をきれいに出すため。
    float3 rim = ComputeRimLight(N, V);
    if (g_rimMode == RIM_ONLY)
    {
        return float4(rim, 1.0f);
    }

    float3 color = ComputeBaseLighting(ApplyNormalMap(N, input.worldPos, input.uv), V, input.uv);

    // リムライトは最後に加算する
    return float4(color + rim, 1.0f);
}
