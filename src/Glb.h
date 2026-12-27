// GLB(3Dモデルのファイル)を読む部分。外部ライブラリは使わない。
// 形・画像・ボーン・動きを取り出す。
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace glb {

// ---- 小さなJSON読み取り ----
struct Json {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    double num = 0;
    std::string str;
    std::vector<Json> arr;
    std::map<std::string, Json> obj;
    bool has(const char* k) const { return obj.count(k) > 0; }
    const Json& operator[](const char* k) const {
        auto it = obj.find(k);
        if (it == obj.end()) throw std::runtime_error(std::string("GLBに項目がありません: ") + k);
        return it->second;
    }
    const Json& operator[](size_t i) const { return arr.at(i); }
    size_t index() const { return (size_t)num; }
    size_t get(const char* k, size_t def) const { return has(k) ? (*this)[k].index() : def; }
};

class JsonParser {
    const char *p, *e;
    [[noreturn]] void fail() { throw std::runtime_error("GLBの中のJSONを読めませんでした"); }
    void ws() { while (p < e && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) ++p; }
    char peek() { ws(); if (p >= e) fail(); return *p; }
    void expect(char c) { if (peek() != c) fail(); ++p; }
    std::string text() {
        expect('"');
        std::string s;
        for (;;) {
            if (p >= e) fail();
            char c = *p++;
            if (c == '"') return s;
            if (c == '\\') {
                if (p >= e) fail();
                char d = *p++;
                if (d == 'n') s += '\n';
                else if (d == 't') s += '\t';
                else if (d == 'u') { if (e - p < 4) fail(); p += 4; s += '?'; }
                else s += d;
            } else s += c;
        }
    }
    Json value(int depth) {
        if (depth > 64) fail();
        Json j;
        char c = peek();
        if (c == '{') {
            j.type = Json::Object; ++p;
            if (peek() == '}') { ++p; return j; }
            for (;;) { std::string k = (ws(), text()); expect(':'); j.obj[k] = value(depth + 1); if (peek() == ',') { ++p; continue; } expect('}'); return j; }
        }
        if (c == '[') {
            j.type = Json::Array; ++p;
            if (peek() == ']') { ++p; return j; }
            for (;;) { j.arr.push_back(value(depth + 1)); if (peek() == ',') { ++p; continue; } expect(']'); return j; }
        }
        if (c == '"') { j.type = Json::String; j.str = text(); return j; }
        auto word = [&](const char* w) { size_t n = strlen(w); if ((size_t)(e - p) >= n && !memcmp(p, w, n)) { p += n; return true; } return false; };
        if (word("true")) { j.type = Json::Bool; j.num = 1; return j; }
        if (word("false")) { j.type = Json::Bool; return j; }
        if (word("null")) return j;
        std::string t;
        while (p < e && (isdigit((unsigned char)*p) || strchr("+-.eE", *p))) t += *p++;
        if (t.empty()) fail();
        j.type = Json::Number; j.num = std::stod(t);
        return j;
    }
public:
    JsonParser(const char* b, size_t n) : p(b), e(b + n) {}
    Json parse() { return value(0); }
};

constexpr size_t kMaxBones = 64;
struct Vertex { float pos[3], normal[3], uv[2]; uint8_t bone[4]; float weight[4]; }; // 1つの点は最大4本のボーンに引っぱられる
struct Transform { float t[3]{ 0, 0, 0 }, r[4]{ 0, 0, 0, 1 }, s[3]{ 1, 1, 1 }; };       // 位置・回転・大きさ
struct Channel { size_t node = 0, size = 3; bool scale = false, step = false; std::vector<float> times, values; };
struct Clip { std::string name; float start = 0, length = 0; std::vector<Channel> channels; };
struct Model {
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<uint8_t> baseColor, normal, orm; // PNGのまま
    std::vector<Transform> nodes; std::vector<std::string> names; std::vector<int> parent; std::vector<size_t> order; // 骨組み(order は親が先に来る順番)
    std::vector<size_t> joints; std::vector<float> inverseBind;
    std::vector<Clip> clips;
};

inline Model Load(const std::wstring& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("assets/hero.glb が見つかりません");
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), {});
    auto u32 = [&](size_t o) { if (o + 4 > d.size()) throw std::runtime_error("GLBが途中で切れています"); uint32_t v; memcpy(&v, &d[o], 4); return v; };
    if (u32(0) != 0x46546C67 || u32(4) != 2) throw std::runtime_error("GLB形式(バージョン2)ではありません");
    size_t jsonLen = u32(12), binHead = 20 + jsonLen, binLen = u32(binHead), bin = binHead + 8;
    if (bin + binLen > d.size()) throw std::runtime_error("GLBが途中で切れています");
    Json j = JsonParser((const char*)&d[20], jsonLen).parse();

    struct Span { const uint8_t* p; size_t count, stride, type; };
    auto view = [&](size_t i, size_t& len) { const Json& v = j["bufferViews"][i]; size_t o = v.get("byteOffset", 0); len = v["byteLength"].index(); if (o + len > binLen) throw std::runtime_error("GLBの範囲外を指しています"); return &d[bin] + o; };
    auto accessor = [&](size_t i, size_t elem) {
        const Json& a = j["accessors"][i];
        size_t len, vi = a["bufferView"].index(); const uint8_t* p = view(vi, len);
        size_t off = a.get("byteOffset", 0), n = a["count"].index(), stride = j["bufferViews"][vi].get("byteStride", elem);
        if (n == 0 || off + stride * (n - 1) + elem > len) throw std::runtime_error("GLBの範囲外を指しています");
        return Span{ p + off, n, stride, a["componentType"].index() };
    };

    Model m;
    const Json& prim = j["meshes"].arr.at(0)["primitives"].arr.at(0);
    const Json& at = prim["attributes"];
    Span P = accessor(at["POSITION"].index(), 12), N = accessor(at["NORMAL"].index(), 12), T = accessor(at["TEXCOORD_0"].index(), 8);
    if (N.count != P.count || T.count != P.count) throw std::runtime_error("GLBの頂点の数がそろっていません");
    Span B = accessor(at["JOINTS_0"].index(), 4), S = accessor(at["WEIGHTS_0"].index(), 16);
    if (B.type != 5121 || S.type != 5126 || B.count != P.count || S.count != P.count) throw std::runtime_error("未対応のボーン形式です");
    m.vertices.resize(P.count);
    for (size_t i = 0; i < P.count; ++i) {
        memcpy(m.vertices[i].pos, P.p + i * P.stride, 12);
        memcpy(m.vertices[i].normal, N.p + i * N.stride, 12);
        memcpy(m.vertices[i].uv, T.p + i * T.stride, 8);
        memcpy(m.vertices[i].bone, B.p + i * B.stride, 4);
        memcpy(m.vertices[i].weight, S.p + i * S.stride, 16);
    }
    size_t ia = prim["indices"].index(); bool wide = j["accessors"][ia]["componentType"].index() == 5125;
    Span I = accessor(ia, wide ? 4 : 2);
    if (I.type != 5125 && I.type != 5123) throw std::runtime_error("未対応の番号形式です");
    m.indices.resize(I.count);
    for (size_t i = 0; i < I.count; ++i) {
        if (wide) memcpy(&m.indices[i], I.p + i * I.stride, 4);
        else { uint16_t v; memcpy(&v, I.p + i * I.stride, 2); m.indices[i] = v; }
        if (m.indices[i] >= m.vertices.size()) throw std::runtime_error("GLBの番号が範囲外です");
    }
    const Json& mat = j["materials"][prim.get("material", 0)];
    const Json& pbr = mat["pbrMetallicRoughness"];
    auto image = [&](const Json& tex) { size_t len, img = j["textures"][tex["index"].index()]["source"].index(); const uint8_t* p = view(j["images"][img]["bufferView"].index(), len); return std::vector<uint8_t>(p, p + len); };
    m.baseColor = image(pbr["baseColorTexture"]);
    m.orm = image(pbr["metallicRoughnessTexture"]);
    m.normal = image(mat["normalTexture"]);

    // ---- 骨組み ----
    auto floats = [&](const Json& v, float* o, size_t n) { for (size_t i = 0; i < n; ++i) o[i] = (float)v[i].num; };
    const auto& nodes = j["nodes"].arr; m.nodes.resize(nodes.size()); m.parent.assign(nodes.size(), -1);
    for (size_t i = 0; i < nodes.size(); ++i) {
        m.names.push_back(nodes[i].has("name") ? nodes[i]["name"].str : "");
        if (nodes[i].has("matrix")) throw std::runtime_error("未対応の骨組みの形式です");
        if (nodes[i].has("translation")) floats(nodes[i]["translation"], m.nodes[i].t, 3);
        if (nodes[i].has("rotation")) floats(nodes[i]["rotation"], m.nodes[i].r, 4);
        if (nodes[i].has("scale")) floats(nodes[i]["scale"], m.nodes[i].s, 3);
        if (nodes[i].has("children")) for (const Json& c : nodes[i]["children"].arr) m.parent.at(c.index()) = (int)i;
    }
    std::vector<bool> done(nodes.size());
    while (m.order.size() < nodes.size()) {
        size_t before = m.order.size();
        for (size_t i = 0; i < nodes.size(); ++i) if (!done[i] && (m.parent[i] < 0 || done[m.parent[i]])) { done[i] = true; m.order.push_back(i); }
        if (m.order.size() == before) throw std::runtime_error("骨組みの親子関係が壊れています");
    }
    const Json& skin = j["skins"].arr.at(0);
    for (const Json& n : skin["joints"].arr) { if (n.index() >= nodes.size()) throw std::runtime_error("GLBの範囲外を指しています"); m.joints.push_back(n.index()); }
    Span M = accessor(skin["inverseBindMatrices"].index(), 64);
    if (m.joints.empty() || m.joints.size() > kMaxBones || M.count < m.joints.size()) throw std::runtime_error("ボーンの数に対応していません");
    m.inverseBind.resize(m.joints.size() * 16);
    for (size_t i = 0; i < m.joints.size(); ++i) memcpy(&m.inverseBind[i * 16], M.p + i * M.stride, 64);
    for (const auto& v : m.vertices) for (uint8_t b : v.bone) if (b >= m.joints.size()) throw std::runtime_error("ボーンの番号が範囲外です");

    // ---- 動き ----
    for (const Json& a : j["animations"].arr) {
        Clip c; c.name = a["name"].str; float lo = 1e9f, hi = 0;
        for (const Json& ch : a["channels"].arr) {
            const std::string& kind = ch["target"]["path"].str; if (kind != "rotation" && kind != "translation" && kind != "scale") continue;
            const Json& s = a["samplers"][ch["sampler"].index()]; Channel o; o.node = ch["target"]["node"].index(); o.scale = kind == "scale"; o.size = kind == "rotation" ? 4 : 3;
            std::string ip = s.has("interpolation") ? s["interpolation"].str : "LINEAR"; o.step = ip == "STEP";
            Span t = accessor(s["input"].index(), 4), v = accessor(s["output"].index(), o.size * 4);
            if (ip == "CUBICSPLINE" || t.type != 5126 || v.type != 5126 || v.count != t.count || o.node >= nodes.size()) throw std::runtime_error("未対応の動きの形式です");
            o.times.resize(t.count); o.values.resize(v.count * o.size);
            for (size_t i = 0; i < t.count; ++i) { memcpy(&o.times[i], t.p + i * t.stride, 4); memcpy(&o.values[i * o.size], v.p + i * v.stride, o.size * 4); }
            lo = std::min(lo, o.times.front()); hi = std::max(hi, o.times.back()); c.channels.push_back(std::move(o));
        }
        if (hi <= lo) throw std::runtime_error("動きの長さが0です");
        c.start = lo; c.length = hi - lo; m.clips.push_back(std::move(c));
    }
    return m;
}
} // namespace glb
