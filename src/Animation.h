// 動きの再生と、動きから動きへのなめらかな切り替え
#pragma once
#include <DirectXMath.h>
#include <algorithm>
#include <cmath>
#include "Glb.h"

struct Pose { std::vector<glb::Transform> nodes; float walk = 0; };

class Animator {
    const glb::Model* model = nullptr;
    size_t clip = 0; float time = 0, fade = 1; Pose from, current;
    static constexpr float kFadeSeconds = 0.25f;

    static glb::Transform Mix(const glb::Transform& a, const glb::Transform& b, float t) {
        using namespace DirectX; glb::Transform o;
        for (int i = 0; i < 3; ++i) { o.t[i] = a.t[i] + (b.t[i] - a.t[i]) * t; o.s[i] = a.s[i] + (b.s[i] - a.s[i]) * t; }
        XMStoreFloat4((XMFLOAT4*)o.r, XMQuaternionNormalize(XMQuaternionSlerp(XMLoadFloat4((const XMFLOAT4*)a.r), XMLoadFloat4((const XMFLOAT4*)b.r), t)));
        return o;
    }
    // ある時刻の姿勢を、前後のコマの間をとって求める
    Pose Sample(size_t c, float at) const {
        using namespace DirectX; Pose p; p.nodes = model->nodes; const auto& a = model->clips[c]; float t = a.start + at; p.walk = a.name == "Walk" ? 1.f : 0.f;
        for (const auto& ch : a.channels) {
            size_t n = ch.times.size(), i = std::upper_bound(ch.times.begin(), ch.times.end(), t) - ch.times.begin(); size_t i1 = std::min(i, n - 1), i0 = i ? i - 1 : 0;
            float d = ch.times[i1] - ch.times[i0], u = ch.step || d <= 0 ? 0 : (t - ch.times[i0]) / d; const float *x = &ch.values[i0 * ch.size], *y = &ch.values[i1 * ch.size]; auto& node = p.nodes[ch.node];
            if (ch.size == 4) XMStoreFloat4((XMFLOAT4*)node.r, XMQuaternionNormalize(XMQuaternionSlerp(XMLoadFloat4((const XMFLOAT4*)x), XMLoadFloat4((const XMFLOAT4*)y), u)));
            else { float* o = ch.scale ? node.s : node.t; for (int k = 0; k < 3; ++k) o[k] = x[k] + (y[k] - x[k]) * u; }
        }
        return p;
    }
public:
    void Init(const glb::Model& m) { model = &m; Set("Idle", 0); }
    const std::string& Name() const { return model->clips[clip].name; }
    float WalkAmount() const { return current.walk; }

    void Set(const std::string& name, float at) { clip = Find(name); time = fmodf(at, model->clips[clip].length); fade = 1; current = Sample(clip, time); }
    void Play(const std::string& name) {
        size_t c = Find(name); if (c == clip && name != "Wave") return; // 手を振るだけは、途中でも最初からやり直せる
        from = current; clip = c; time = 0; fade = 0;
    }
    void Update(float dt) {
        time += dt; const auto& a = model->clips[clip];
        if (a.name == "Wave" && time >= a.length - kFadeSeconds) Play("Idle"); // 1回振ったら待機へ戻る
        else time = fmodf(time, a.length);
        fade = std::min(1.f, fade + dt / kFadeSeconds); Pose p = Sample(clip, time);
        if (fade < 1) { float u = fade * fade * (3 - 2 * fade); for (size_t i = 0; i < p.nodes.size(); ++i) p.nodes[i] = Mix(from.nodes[i], p.nodes[i], u); p.walk = from.walk + (p.walk - from.walk) * u; }
        current = std::move(p);
    }
    // 勇者から見た、各ボーンの位置と向き
    std::vector<DirectX::XMMATRIX> Bones() const {
        using namespace DirectX; std::vector<XMMATRIX> world(model->nodes.size());
        for (size_t i : model->order) { // 親が必ず先に来る順番
            const auto& n = current.nodes[i]; XMMATRIX l = XMMatrixScaling(n.s[0], n.s[1], n.s[2]) * XMMatrixRotationQuaternion(XMLoadFloat4((const XMFLOAT4*)n.r)) * XMMatrixTranslation(n.t[0], n.t[1], n.t[2]);
            world[i] = model->parent[i] < 0 ? l : l * world[model->parent[i]];
        }
        return world;
    }
    // 「最初の姿勢からどう動いたか」に直して、GPUへ渡す形にする
    void Skin(const std::vector<DirectX::XMMATRIX>& bones, const DirectX::XMMATRIX& root, DirectX::XMFLOAT4X4* out) const {
        using namespace DirectX;
        for (size_t b = 0; b < model->joints.size(); ++b) XMStoreFloat4x4(&out[b], XMLoadFloat4x4((const XMFLOAT4X4*)&model->inverseBind[b * 16]) * bones[model->joints[b]] * root);
    }
private:
    size_t Find(const std::string& n) const { for (size_t i = 0; i < model->clips.size(); ++i) if (model->clips[i].name == n) return i; throw std::runtime_error("動きが見つかりません: " + n); }
};
