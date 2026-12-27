// DirectX 12 リムライト サンプル
//
// リムライトの計算本体は shaders/RimLight.hlsl の ComputeRimLight() にある。
// このファイルはウィンドウ、DirectX 12 の初期化、モデルの転送、描画を担当する。
// 3D モデル（assets/hero.glb）の読み込みは Glb.h、動きの再生は Animation.h にある。

#include <windows.h>
#include <windowsx.h>
#include <wrl/client.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <wincodec.h>
#include <DirectXMath.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

#include "Glb.h"
#include "Animation.h"

using namespace DirectX;
using Microsoft::WRL::ComPtr;

// ---------------------------------------------------------------------------
// 定数・データ構造
// ---------------------------------------------------------------------------

constexpr UINT        kFrameCount       = 2;
constexpr UINT        kSampleCount      = 4; // 輪郭が主役なので MSAA でなめらかにする
constexpr UINT        kTextureCount     = 3; // ベースカラー、法線、ORM（粗さ・金属）
constexpr UINT        kCbAlign          = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT; // 256
constexpr UINT        kSceneCbSize      = kCbAlign;
constexpr UINT        kBonesCbSize      = glb::kMaxBones * sizeof(XMFLOAT4X4);
constexpr DXGI_FORMAT kBackBufferFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr DXGI_FORMAT kRenderFormat     = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; // 書き込み時にガンマ補正
constexpr DXGI_FORMAT kDepthFormat      = DXGI_FORMAT_D32_FLOAT;
constexpr float       kClearColor[4]    = { 0.008f, 0.010f, 0.018f, 1.0f };

enum class RimMode : int { Off, Fresnel, Directional, RimOnly }; // HLSL の RIM_* と対応

// HLSL の cbuffer と同じ並び（float3 の直後にスカラーを置き 16 バイト境界に揃える）
struct SceneConstants
{
    XMFLOAT4X4 viewProj;
    XMFLOAT3   cameraPos;
    float      rimPower;
    XMFLOAT3   rimColor;
    float      rimIntensity;
    XMFLOAT3   toKeyLight;
    int        rimMode;
    XMFLOAT3   toRimLight;
    float      pad;
};

static_assert(sizeof(SceneConstants) <= kSceneCbSize && kBonesCbSize % kCbAlign == 0);

struct RimColor
{
    const wchar_t* name;
    XMFLOAT3       value;
};

constexpr RimColor kRimColors[] = {
    { L"青",   { 0.15f, 0.50f, 1.00f } },
    { L"橙",   { 1.00f, 0.35f, 0.05f } },
    { L"緑",   { 0.10f, 1.00f, 0.35f } },
    { L"白",   { 1.00f, 1.00f, 1.00f } },
};

struct Motion
{
    const wchar_t* label;
    const char*    clip; // hero.glb に入っている動きの名前
};

constexpr Motion kMotions[] = { { L"待機", "Idle" }, { L"手を振る", "Wave" }, { L"歩く", "Walk" } };

// ---------------------------------------------------------------------------
// ヘルパー
// ---------------------------------------------------------------------------

void ThrowIfFailed(HRESULT hr, const char* what)
{
    if (FAILED(hr))
    {
        char message[256];
        std::snprintf(message, sizeof(message), "%s failed (HRESULT 0x%08X)", what, static_cast<unsigned>(hr));
        throw std::runtime_error(message);
    }
}

std::wstring ExeDirectory()
{
    wchar_t path[32768];
    const DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    const std::wstring full(path, length);
    return full.substr(0, full.find_last_of(L"\\/") + 1);
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource   = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter  = after;
    return barrier;
}

// ---------------------------------------------------------------------------
// アプリケーション本体
// ---------------------------------------------------------------------------

class RimLightApp
{
public:
    ~RimLightApp()
    {
        if (m_fenceEvent)
        {
            try { WaitForGpu(); } catch (...) {} // GPU が使用中のリソースを解放しないようにする
            CloseHandle(m_fenceEvent);
        }
    }

    void Initialize(HWND hwnd)
    {
        m_hwnd = hwnd;
        RECT rc{};
        GetClientRect(hwnd, &rc);
        m_width  = std::max<UINT>(1, rc.right);
        m_height = std::max<UINT>(1, rc.bottom);

        CreateDeviceAndSwapChain();
        CreateRenderTargets();
        CreateRootSignature();
        CreatePipelineState();
        CreateConstantBuffers();

        LoadModel();

        m_lastTime = std::chrono::steady_clock::now();
        UpdateTitle();
    }

    void Resize(UINT width, UINT height)
    {
        if (width == 0 || height == 0 || (width == m_width && height == m_height))
        {
            return;
        }
        WaitForGpu();
        for (auto& buffer : m_backBuffers)
        {
            buffer.Reset();
        }
        m_msaaColor.Reset();
        m_depth.Reset();

        ThrowIfFailed(m_swapChain->ResizeBuffers(kFrameCount, width, height, kBackBufferFormat, 0), "ResizeBuffers");
        m_width  = width;
        m_height = height;
        CreateRenderTargets();
    }

    void Render()
    {
        Update();

        const UINT frame = m_swapChain->GetCurrentBackBufferIndex();
        WaitForFence(m_frameFenceValues[frame]); // このフレーム用のリソースを GPU が使い終えるのを待つ

        WriteConstants(frame);

        ThrowIfFailed(m_allocators[frame]->Reset(), "CommandAllocator::Reset");
        ThrowIfFailed(m_commandList->Reset(m_allocators[frame].Get(), m_pipelineState.Get()), "CommandList::Reset");

        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_CPU_DESCRIPTOR_HANDLE dsv = m_dsvHeap->GetCPUDescriptorHandleForHeapStart();
        m_commandList->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        m_commandList->ClearRenderTargetView(rtv, kClearColor, 0, nullptr);
        m_commandList->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

        const D3D12_VIEWPORT viewport{ 0.0f, 0.0f, static_cast<float>(m_width), static_cast<float>(m_height), 0.0f, 1.0f };
        const D3D12_RECT     scissor{ 0, 0, static_cast<LONG>(m_width), static_cast<LONG>(m_height) };
        m_commandList->RSSetViewports(1, &viewport);
        m_commandList->RSSetScissorRects(1, &scissor);

        m_commandList->SetGraphicsRootSignature(m_rootSignature.Get());
        m_commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        // 定数バッファーの先頭がシーン用、その後ろがボーン行列
        const D3D12_GPU_VIRTUAL_ADDRESS cb = m_constantBuffers[frame]->GetGPUVirtualAddress();
        ID3D12DescriptorHeap* heaps[] = { m_srvHeap.Get() };
        m_commandList->SetDescriptorHeaps(1, heaps);
        m_commandList->SetGraphicsRootConstantBufferView(0, cb);
        m_commandList->SetGraphicsRootConstantBufferView(1, cb + kSceneCbSize);
        m_commandList->SetGraphicsRootDescriptorTable(2, m_srvHeap->GetGPUDescriptorHandleForHeapStart());
        m_commandList->IASetVertexBuffers(0, 1, &m_vbv);
        m_commandList->IASetIndexBuffer(&m_ibv);
        m_commandList->DrawIndexedInstanced(m_indexCount, 1, 0, 0, 0);

        // MSAA の描画結果をバックバッファーへ解決（Resolve）する
        ID3D12Resource* backBuffer = m_backBuffers[frame].Get();
        const D3D12_RESOURCE_BARRIER toResolve[] = {
            Transition(m_msaaColor.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE),
            Transition(backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RESOLVE_DEST),
        };
        m_commandList->ResourceBarrier(static_cast<UINT>(std::size(toResolve)), toResolve);
        m_commandList->ResolveSubresource(backBuffer, 0, m_msaaColor.Get(), 0, kBackBufferFormat);
        const D3D12_RESOURCE_BARRIER toPresent[] = {
            Transition(m_msaaColor.Get(), D3D12_RESOURCE_STATE_RESOLVE_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
            Transition(backBuffer, D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_PRESENT),
        };
        m_commandList->ResourceBarrier(static_cast<UINT>(std::size(toPresent)), toPresent);

        ThrowIfFailed(m_commandList->Close(), "CommandList::Close");
        ID3D12CommandList* lists[] = { m_commandList.Get() };
        m_queue->ExecuteCommandLists(1, lists);
        ThrowIfFailed(m_swapChain->Present(1, 0), "Present");

        m_frameFenceValues[frame] = Signal();
    }

    void OnKeyDown(WPARAM key)
    {
        switch (key)
        {
        case '1':       m_rimMode = RimMode::Off;         break;
        case '2':       m_rimMode = RimMode::Fresnel;     break;
        case '3':       m_rimMode = RimMode::Directional; break;
        case '4':       m_rimMode = RimMode::RimOnly;     break;
        case VK_UP:     m_rimPower = std::min(m_rimPower + 0.25f, 12.0f);        break;
        case VK_DOWN:   m_rimPower = std::max(m_rimPower - 0.25f, 0.5f);         break;
        case VK_RIGHT:  m_rimIntensity = std::min(m_rimIntensity + 0.1f, 10.0f); break;
        case VK_LEFT:   m_rimIntensity = std::max(m_rimIntensity - 0.1f, 0.0f);  break;
        case 'C':       m_colorIndex = (m_colorIndex + 1) % std::size(kRimColors); break;
        case 'M':
            m_motionIndex = (m_motionIndex + 1) % std::size(kMotions);
            m_animator.Play(kMotions[m_motionIndex].clip);
            break;
        case 'F':
            m_faceView       = !m_faceView;
            m_cameraDistance = m_faceView ? 1.1f : 3.6f;
            break;
        case VK_SPACE:  m_rotating = !m_rotating;         break;
        case VK_ESCAPE: DestroyWindow(m_hwnd);            return;
        default:        return;
        }
        UpdateTitle();
    }

    void OrbitCamera(int dx, int dy)
    {
        m_cameraYaw  -= dx * 0.008f;
        m_cameraPitch = std::clamp(m_cameraPitch + dy * 0.008f, -1.4f, 1.4f);
    }

    void ZoomCamera(float wheelSteps)
    {
        m_cameraDistance = std::clamp(m_cameraDistance * std::pow(0.88f, wheelSteps), 0.5f, 9.0f);
    }

private:
    // --- 初期化 ------------------------------------------------------------

    void CreateDeviceAndSwapChain()
    {
        UINT factoryFlags = 0;
#ifdef _DEBUG
        // 「グラフィックス ツール」（Windows のオプション機能）がある場合だけ有効になる
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
        {
            debug->EnableDebugLayer();
            factoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
        }
#endif
        ComPtr<IDXGIFactory6> factory;
        ThrowIfFailed(CreateDXGIFactory2(factoryFlags, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");

        // 高性能な GPU を優先し、使えるものがなければソフトウェア描画（WARP）にする
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0; !m_device && SUCCEEDED(factory->EnumAdapterByGpuPreference(
                 i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(adapter.ReleaseAndGetAddressOf()))); ++i)
        {
            DXGI_ADAPTER_DESC1 desc{};
            adapter->GetDesc1(&desc);
            if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
            {
                D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device));
            }
        }
        if (!m_device)
        {
            ThrowIfFailed(factory->EnumWarpAdapter(IID_PPV_ARGS(adapter.ReleaseAndGetAddressOf())), "EnumWarpAdapter");
            ThrowIfFailed(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device)), "D3D12CreateDevice");
        }

        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ThrowIfFailed(m_device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&m_queue)), "CreateCommandQueue");

        DXGI_SWAP_CHAIN_DESC1 swapDesc{};
        swapDesc.Width            = m_width;
        swapDesc.Height           = m_height;
        swapDesc.Format           = kBackBufferFormat;
        swapDesc.SampleDesc.Count = 1; // フリップモデルのバックバッファーは MSAA にできない
        swapDesc.BufferUsage      = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        swapDesc.BufferCount      = kFrameCount;
        swapDesc.SwapEffect       = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        ComPtr<IDXGISwapChain1> swapChain;
        ThrowIfFailed(factory->CreateSwapChainForHwnd(m_queue.Get(), m_hwnd, &swapDesc, nullptr, nullptr, &swapChain),
                      "CreateSwapChainForHwnd");
        ThrowIfFailed(swapChain.As(&m_swapChain), "IDXGISwapChain3");
        factory->MakeWindowAssociation(m_hwnd, DXGI_MWA_NO_ALT_ENTER);

        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.NumDescriptors = 1;
        heapDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        ThrowIfFailed(m_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_rtvHeap)), "CreateDescriptorHeap(RTV)");
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        ThrowIfFailed(m_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_dsvHeap)), "CreateDescriptorHeap(DSV)");
        heapDesc.NumDescriptors = kTextureCount;
        heapDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ThrowIfFailed(m_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_srvHeap)), "CreateDescriptorHeap(SRV)");

        for (auto& allocator : m_allocators)
        {
            ThrowIfFailed(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
                          "CreateCommandAllocator");
        }
        ThrowIfFailed(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_allocators[0].Get(), nullptr,
                                                  IID_PPV_ARGS(&m_commandList)), "CreateCommandList");
        ThrowIfFailed(m_commandList->Close(), "CommandList::Close");

        ThrowIfFailed(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)), "CreateFence");
        m_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!m_fenceEvent)
        {
            throw std::runtime_error("CreateEvent failed");
        }
    }

    // ウィンドウサイズに依存するリソース
    void CreateRenderTargets()
    {
        for (UINT i = 0; i < kFrameCount; ++i)
        {
            ThrowIfFailed(m_swapChain->GetBuffer(i, IID_PPV_ARGS(&m_backBuffers[i])), "SwapChain::GetBuffer");
        }

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width            = m_width;
        desc.Height           = m_height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels        = 1;
        desc.SampleDesc.Count = kSampleCount;

        // sRGB で描画し UNORM として Resolve するため、リソース自体は TYPELESS にする
        desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
        desc.Flags  = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE clear{};
        clear.Format = kRenderFormat;
        std::copy(std::begin(kClearColor), std::end(kClearColor), clear.Color);
        ThrowIfFailed(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                        D3D12_RESOURCE_STATE_RENDER_TARGET, &clear,
                                                        IID_PPV_ARGS(&m_msaaColor)), "Create MSAA color");
        D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
        rtvDesc.Format        = kRenderFormat;
        rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
        m_device->CreateRenderTargetView(m_msaaColor.Get(), &rtvDesc, m_rtvHeap->GetCPUDescriptorHandleForHeapStart());

        desc.Format = kDepthFormat;
        desc.Flags  = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        clear = {};
        clear.Format             = kDepthFormat;
        clear.DepthStencil.Depth = 1.0f;
        ThrowIfFailed(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                        D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear,
                                                        IID_PPV_ARGS(&m_depth)), "Create depth buffer");
        m_device->CreateDepthStencilView(m_depth.Get(), nullptr, m_dsvHeap->GetCPUDescriptorHandleForHeapStart());
    }

    void CreateRootSignature()
    {
        D3D12_ROOT_PARAMETER params[3]{};
        for (UINT i = 0; i < 2; ++i) // b0: シーン、b1: ボーン行列
        {
            params[i].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[i].Descriptor.ShaderRegister = i;
            params[i].ShaderVisibility          = D3D12_SHADER_VISIBILITY_ALL;
        }
        const D3D12_DESCRIPTOR_RANGE textures{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kTextureCount, 0, 0, 0 }; // t0～t2
        params[2].ParameterType    = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable  = { 1, &textures };
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter           = D3D12_FILTER_ANISOTROPIC;
        sampler.MaxAnisotropy    = 8;
        sampler.AddressU         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressV         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressW         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxLOD           = D3D12_FLOAT32_MAX;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters     = static_cast<UINT>(std::size(params));
        desc.pParameters       = params;
        desc.NumStaticSamplers = 1;
        desc.pStaticSamplers   = &sampler;
        desc.Flags             = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> blob, error;
        ThrowIfFailed(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error),
                      "D3D12SerializeRootSignature");
        ThrowIfFailed(m_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                    IID_PPV_ARGS(&m_rootSignature)), "CreateRootSignature");
    }

    static ComPtr<ID3DBlob> CompileShader(const std::wstring& path, const char* entry, const char* target)
    {
        UINT flags = D3DCOMPILE_ENABLE_STRICTNESS;
#ifdef _DEBUG
        flags |= D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#endif
        ComPtr<ID3DBlob> code, error;
        const HRESULT hr = D3DCompileFromFile(path.c_str(), nullptr, nullptr, entry, target, flags, 0, &code, &error);
        if (FAILED(hr) && error)
        {
            throw std::runtime_error(static_cast<const char*>(error->GetBufferPointer()));
        }
        ThrowIfFailed(hr, "D3DCompileFromFile (shaders/RimLight.hlsl)");
        return code;
    }

    void CreatePipelineState()
    {
        const std::wstring     path = ExeDirectory() + L"shaders\\RimLight.hlsl";
        const ComPtr<ID3DBlob> vs   = CompileShader(path, "VSMain", "vs_5_1");
        const ComPtr<ID3DBlob> ps   = CompileShader(path, "PSMain", "ps_5_1");

        const D3D12_INPUT_ELEMENT_DESC layout[] = {
            { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0, offsetof(glb::Vertex, pos),    D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
            { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT,    0, offsetof(glb::Vertex, normal), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, offsetof(glb::Vertex, uv),     D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
            { "BONE",     0, DXGI_FORMAT_R8G8B8A8_UINT,      0, offsetof(glb::Vertex, bone),   D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
            { "WEIGHT",   0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(glb::Vertex, weight), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        };

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature        = m_rootSignature.Get();
        desc.VS                    = { vs->GetBufferPointer(), vs->GetBufferSize() };
        desc.PS                    = { ps->GetBufferPointer(), ps->GetBufferSize() };
        desc.InputLayout           = { layout, static_cast<UINT>(std::size(layout)) };
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.SampleMask            = UINT_MAX;
        desc.SampleDesc.Count      = kSampleCount;
        desc.NumRenderTargets      = 1;
        desc.RTVFormats[0]         = kRenderFormat;
        desc.DSVFormat             = kDepthFormat;

        desc.RasterizerState.FillMode          = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode          = D3D12_CULL_MODE_NONE; // マントなどの裏面も見える両面モデル
        desc.RasterizerState.FrontCounterClockwise = TRUE;             // glTF は反時計回りが表
        desc.RasterizerState.DepthClipEnable   = TRUE;
        desc.RasterizerState.MultisampleEnable = TRUE;

        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

        desc.DepthStencilState.DepthEnable    = TRUE;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        desc.DepthStencilState.DepthFunc      = D3D12_COMPARISON_FUNC_LESS;

        ThrowIfFailed(m_device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_pipelineState)),
                      "CreateGraphicsPipelineState");
    }

    // CPU から書き込めるバッファーを作る
    ComPtr<ID3D12Resource> CreateUploadBuffer(UINT64 size)
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width            = size;
        desc.Height           = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels        = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> buffer;
        ThrowIfFailed(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                        IID_PPV_ARGS(&buffer)), "Create upload buffer");
        return buffer;
    }

    static void* MapForWrite(ID3D12Resource* buffer)
    {
        const D3D12_RANGE noRead{ 0, 0 };
        void* data = nullptr;
        ThrowIfFailed(buffer->Map(0, &noRead, &data), "Resource::Map");
        return data;
    }

    void CreateConstantBuffers()
    {
        for (UINT i = 0; i < kFrameCount; ++i)
        {
            m_constantBuffers[i] = CreateUploadBuffer(kSceneCbSize + kBonesCbSize);
            m_constantData[i]    = static_cast<uint8_t*>(MapForWrite(m_constantBuffers[i].Get())); // Map したまま使う
        }
    }

    // --- モデルの転送 ------------------------------------------------------

    // GPU 専用メモリ（DEFAULT ヒープ）にリソースを作る。中身は UPLOAD ヒープ経由でコピーする。
    ComPtr<ID3D12Resource> CreateDefaultResource(const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state)
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        ComPtr<ID3D12Resource> resource;
        ThrowIfFailed(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                                        IID_PPV_ARGS(&resource)), "Create default resource");
        return resource;
    }

    ComPtr<ID3D12Resource> UploadBuffer(const void* data, UINT size, D3D12_RESOURCE_STATES after)
    {
        ComPtr<ID3D12Resource> upload = CreateUploadBuffer(size);
        std::memcpy(MapForWrite(upload.Get()), data, size);
        upload->Unmap(0, nullptr);

        // バッファーは COMMON で作り、コピー時に自動で COPY_DEST へ遷移する
        ComPtr<ID3D12Resource> buffer = CreateDefaultResource(upload->GetDesc(), D3D12_RESOURCE_STATE_COMMON);
        m_commandList->CopyBufferRegion(buffer.Get(), 0, upload.Get(), 0, size);
        const D3D12_RESOURCE_BARRIER barrier = Transition(buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, after);
        m_commandList->ResourceBarrier(1, &barrier);
        m_uploads.push_back(upload);
        return buffer;
    }

    // PNG を展開し、縮小版（ミップマップ）を作って GPU へ送る
    void LoadTexture(UINT slot, const std::vector<uint8_t>& png, bool srgb)
    {
        constexpr const char* kError = "Decode texture";
        ComPtr<IWICImagingFactory>    wic;
        ComPtr<IWICStream>            stream;
        ComPtr<IWICBitmapDecoder>     decoder;
        ComPtr<IWICBitmapFrameDecode> source;
        ComPtr<IWICFormatConverter>   image;
        ThrowIfFailed(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)), kError);
        ThrowIfFailed(wic->CreateStream(&stream), kError);
        ThrowIfFailed(stream->InitializeFromMemory(const_cast<BYTE*>(png.data()), static_cast<DWORD>(png.size())), kError);
        ThrowIfFailed(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder), kError);
        ThrowIfFailed(decoder->GetFrame(0, &source), kError);
        ThrowIfFailed(wic->CreateFormatConverter(&image), kError);
        ThrowIfFailed(image->Initialize(source.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                        WICBitmapPaletteTypeCustom), kError);
        UINT width = 0, height = 0;
        ThrowIfFailed(image->GetSize(&width, &height), kError);

        std::vector<std::vector<uint8_t>> mips(1);
        mips[0].resize(static_cast<size_t>(width) * height * 4);
        ThrowIfFailed(image->CopyPixels(nullptr, width * 4, static_cast<UINT>(mips[0].size()), mips[0].data()), kError);

        // 2x2 画素の平均で縮小する。色は明るさが変わらないようにリニア空間で平均する。
        const float gamma = srgb ? 2.2f : 1.0f;
        float toLinear[256];
        for (int i = 0; i < 256; ++i)
        {
            toLinear[i] = std::pow(i / 255.0f, gamma);
        }
        for (UINT w = width / 2, h = height / 2; w > 0 && h > 0 && mips.size() < 6; w /= 2, h /= 2)
        {
            const std::vector<uint8_t>& src      = mips.back();
            const size_t                srcPitch = static_cast<size_t>(width >> (mips.size() - 1)) * 4;
            std::vector<uint8_t>        dst(static_cast<size_t>(w) * h * 4);
            for (size_t i = 0; i < dst.size(); ++i)
            {
                const size_t x = i / 4 % w, y = i / 4 / w;
                const size_t p = y * 2 * srcPitch + x * 8 + i % 4;
                const float  average = (toLinear[src[p]] + toLinear[src[p + 4]] +
                                        toLinear[src[p + srcPitch]] + toLinear[src[p + srcPitch + 4]]) * 0.25f;
                dst[i] = static_cast<uint8_t>(std::pow(average, 1.0f / gamma) * 255.0f + 0.5f);
            }
            mips.push_back(std::move(dst));
        }

        const UINT mipCount = static_cast<UINT>(mips.size());
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width            = width;
        desc.Height           = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels        = static_cast<UINT16>(mipCount);
        desc.Format           = srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        m_textures[slot] = CreateDefaultResource(desc, D3D12_RESOURCE_STATE_COPY_DEST);

        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts(mipCount);
        UINT64 totalSize = 0;
        m_device->GetCopyableFootprints(&desc, 0, mipCount, 0, layouts.data(), nullptr, nullptr, &totalSize);
        ComPtr<ID3D12Resource> upload = CreateUploadBuffer(totalSize);
        auto* mapped = static_cast<uint8_t*>(MapForWrite(upload.Get()));
        for (UINT mip = 0; mip < mipCount; ++mip)
        {
            const D3D12_SUBRESOURCE_FOOTPRINT& footprint = layouts[mip].Footprint;
            const size_t rowSize = static_cast<size_t>(footprint.Width) * 4;
            for (UINT y = 0; y < footprint.Height; ++y)
            {
                std::memcpy(mapped + layouts[mip].Offset + static_cast<size_t>(y) * footprint.RowPitch,
                            mips[mip].data() + y * rowSize, rowSize);
            }
            D3D12_TEXTURE_COPY_LOCATION to{}, from{};
            to.pResource         = m_textures[slot].Get();
            to.Type              = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            to.SubresourceIndex  = mip;
            from.pResource       = upload.Get();
            from.Type            = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint = layouts[mip];
            m_commandList->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
        upload->Unmap(0, nullptr);
        m_uploads.push_back(upload);

        const D3D12_RESOURCE_BARRIER barrier = Transition(m_textures[slot].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                          D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        m_commandList->ResourceBarrier(1, &barrier);

        D3D12_CPU_DESCRIPTOR_HANDLE srv = m_srvHeap->GetCPUDescriptorHandleForHeapStart();
        srv.ptr += static_cast<SIZE_T>(slot) * m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        m_device->CreateShaderResourceView(m_textures[slot].Get(), nullptr, srv);
    }

    void LoadModel()
    {
        m_model = glb::Load(ExeDirectory() + L"assets\\hero.glb");
        m_animator.Init(m_model);

        ThrowIfFailed(m_commandList->Reset(m_allocators[0].Get(), nullptr), "CommandList::Reset");

        const UINT vbSize = static_cast<UINT>(m_model.vertices.size() * sizeof(glb::Vertex));
        const UINT ibSize = static_cast<UINT>(m_model.indices.size() * sizeof(uint32_t));
        m_vertexBuffer = UploadBuffer(m_model.vertices.data(), vbSize, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        m_indexBuffer  = UploadBuffer(m_model.indices.data(), ibSize, D3D12_RESOURCE_STATE_INDEX_BUFFER);
        m_vbv        = { m_vertexBuffer->GetGPUVirtualAddress(), vbSize, sizeof(glb::Vertex) };
        m_ibv        = { m_indexBuffer->GetGPUVirtualAddress(), ibSize, DXGI_FORMAT_R32_UINT };
        m_indexCount = static_cast<UINT>(m_model.indices.size());

        LoadTexture(0, m_model.baseColor, true);
        LoadTexture(1, m_model.normal, false);
        LoadTexture(2, m_model.orm, false);

        ThrowIfFailed(m_commandList->Close(), "CommandList::Close");
        ID3D12CommandList* lists[] = { m_commandList.Get() };
        m_queue->ExecuteCommandLists(1, lists);
        WaitForGpu();

        // GPU へ送り終えたので、CPU 側の分は捨てる（骨組みと動きのデータは再生に使う）
        m_uploads.clear();
        m_model.vertices  = {};
        m_model.indices   = {};
        m_model.baseColor = {};
        m_model.normal    = {};
        m_model.orm       = {};
    }

    // --- 毎フレームの処理 --------------------------------------------------

    void Update()
    {
        const auto  now     = std::chrono::steady_clock::now();
        const float elapsed = std::chrono::duration<float>(now - m_lastTime).count();
        m_lastTime = now;
        if (m_rotating)
        {
            m_angle = std::fmod(m_angle + elapsed * 0.6f, XM_2PI);
        }
        m_animator.Update(elapsed);
        if (m_motionIndex != 0 && m_animator.Name() == kMotions[0].clip)
        {
            m_motionIndex = 0; // 手を振り終えると自動で待機に戻る
            UpdateTitle();
        }
    }

    void WriteConstants(UINT frame)
    {
        // glTF に合わせて右手座標系を使う。モデルの正面は +Z。
        const XMVECTOR target = XMVectorSet(0.0f, m_faceView ? 1.55f : 0.92f, 0.0f, 1.0f);
        const XMVECTOR eye    = target + m_cameraDistance * XMVectorSet(
            std::cos(m_cameraPitch) * std::sin(m_cameraYaw),
            std::sin(m_cameraPitch),
            std::cos(m_cameraPitch) * std::cos(m_cameraYaw), 0.0f);
        const float    aspect = static_cast<float>(m_width) / static_cast<float>(m_height);
        const XMMATRIX view   = XMMatrixLookAtRH(eye, target, XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f));
        const XMMATRIX proj   = XMMatrixPerspectiveFovRH(XMConvertToRadians(35.0f), aspect, 0.05f, 50.0f);

        SceneConstants scene{};
        XMStoreFloat4x4(&scene.viewProj, view * proj);
        XMStoreFloat3(&scene.cameraPos, eye);
        scene.rimPower     = m_rimPower;
        scene.rimColor     = kRimColors[m_colorIndex].value;
        scene.rimIntensity = m_rimIntensity;
        scene.rimMode      = static_cast<int>(m_rimMode);
        // 主光源は左上手前、リム用ライトは右上の奥（物体の背後）に置く
        XMStoreFloat3(&scene.toKeyLight, XMVector3Normalize(XMVectorSet(-0.6f, 0.7f, 0.6f, 0.0f)));
        XMStoreFloat3(&scene.toRimLight, XMVector3Normalize(XMVectorSet(0.9f, 0.4f, -0.4f, 0.0f)));
        std::memcpy(m_constantData[frame], &scene, sizeof(scene));

        // 向き（回転）はボーン行列に含めて渡す
        XMFLOAT4X4 bones[glb::kMaxBones]{};
        m_animator.Skin(m_animator.Bones(), XMMatrixRotationY(m_angle), bones);
        std::memcpy(m_constantData[frame] + kSceneCbSize, bones, sizeof(bones));
    }

    void UpdateTitle()
    {
        static const wchar_t* const names[] = { L"なし", L"フレネル", L"指向性", L"リムのみ" };
        wchar_t title[256];
        swprintf_s(title, L"DX12 リムライト | モード[1-4]: %s | 指数[↑↓]: %.2f | 強さ[←→]: %.1f | 色[C]: %s | 動き[M]: %s | 回転[Space]: %s",
                   names[static_cast<int>(m_rimMode)], m_rimPower, m_rimIntensity,
                   kRimColors[m_colorIndex].name, kMotions[m_motionIndex].label, m_rotating ? L"ON" : L"OFF");
        SetWindowTextW(m_hwnd, title);
    }

    // --- GPU との同期 ------------------------------------------------------

    UINT64 Signal()
    {
        ThrowIfFailed(m_queue->Signal(m_fence.Get(), ++m_fenceValue), "CommandQueue::Signal");
        return m_fenceValue;
    }

    void WaitForFence(UINT64 value)
    {
        if (m_fence->GetCompletedValue() < value)
        {
            ThrowIfFailed(m_fence->SetEventOnCompletion(value, m_fenceEvent), "SetEventOnCompletion");
            WaitForSingleObject(m_fenceEvent, INFINITE);
        }
    }

    void WaitForGpu() { WaitForFence(Signal()); }

    // --- メンバー変数 ------------------------------------------------------

    HWND m_hwnd   = nullptr;
    UINT m_width  = 0;
    UINT m_height = 0;

    ComPtr<ID3D12Device>              m_device;
    ComPtr<ID3D12CommandQueue>        m_queue;
    ComPtr<IDXGISwapChain3>           m_swapChain;
    ComPtr<ID3D12DescriptorHeap>      m_rtvHeap;
    ComPtr<ID3D12DescriptorHeap>      m_dsvHeap;
    ComPtr<ID3D12CommandAllocator>    m_allocators[kFrameCount];
    ComPtr<ID3D12GraphicsCommandList> m_commandList;
    ComPtr<ID3D12Resource>            m_backBuffers[kFrameCount];
    ComPtr<ID3D12Resource>            m_msaaColor;
    ComPtr<ID3D12Resource>            m_depth;
    ComPtr<ID3D12RootSignature>       m_rootSignature;
    ComPtr<ID3D12PipelineState>       m_pipelineState;
    ComPtr<ID3D12Resource>            m_constantBuffers[kFrameCount];
    uint8_t*                          m_constantData[kFrameCount]{};
    ComPtr<ID3D12DescriptorHeap>      m_srvHeap;
    ComPtr<ID3D12Resource>            m_vertexBuffer;
    ComPtr<ID3D12Resource>            m_indexBuffer;
    ComPtr<ID3D12Resource>            m_textures[kTextureCount];
    std::vector<ComPtr<ID3D12Resource>> m_uploads; // 転送が終わるまで残しておく
    D3D12_VERTEX_BUFFER_VIEW          m_vbv{};
    D3D12_INDEX_BUFFER_VIEW           m_ibv{};
    UINT                              m_indexCount = 0;

    glb::Model m_model;
    Animator   m_animator;

    ComPtr<ID3D12Fence> m_fence;
    HANDLE              m_fenceEvent = nullptr;
    UINT64              m_fenceValue = 0;
    UINT64              m_frameFenceValues[kFrameCount]{};

    // 操作で変わる設定
    RimMode m_rimMode        = RimMode::Fresnel;
    float   m_rimPower       = 3.5f;
    float   m_rimIntensity   = 2.5f;
    size_t  m_colorIndex     = 0;
    size_t  m_motionIndex    = 0;
    bool    m_faceView       = false;
    bool    m_rotating       = true;
    float   m_angle          = 0.0f;
    float   m_cameraYaw      = 0.0f;
    float   m_cameraPitch    = 0.08f;
    float   m_cameraDistance = 3.6f;
    std::chrono::steady_clock::time_point m_lastTime;
};

// ---------------------------------------------------------------------------
// ウィンドウ
// ---------------------------------------------------------------------------

// ウィンドウプロシージャから例外を外へ出せないため、リサイズは記録だけして
// メインループ側で処理する。
struct WindowState
{
    HWND         hwnd      = nullptr;
    RimLightApp* app       = nullptr;
    POINT        lastMouse = {};
    bool         resized   = false;

    // 例外で Run() を抜けた後に、破棄済みの状態が参照されないようにする
    ~WindowState() { SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0); }
};

LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_DESTROY)
    {
        PostQuitMessage(0);
        return 0;
    }

    auto* state = reinterpret_cast<WindowState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!state)
    {
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    switch (message)
    {
    case WM_SIZE:
        state->resized = true;
        return 0;
    case WM_KEYDOWN:
        state->app->OnKeyDown(wParam);
        return 0;
    case WM_LBUTTONDOWN:
        SetCapture(hwnd);
        state->lastMouse = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        return 0;
    case WM_LBUTTONUP:
        ReleaseCapture();
        return 0;
    case WM_MOUSEMOVE:
        if (GetCapture() == hwnd)
        {
            const POINT mouse{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            state->app->OrbitCamera(mouse.x - state->lastMouse.x, mouse.y - state->lastMouse.y);
            state->lastMouse = mouse;
        }
        return 0;
    case WM_MOUSEWHEEL:
        state->app->ZoomCamera(static_cast<float>(GET_WHEEL_DELTA_WPARAM(wParam)) / WHEEL_DELTA);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

int Run(HINSTANCE instance, int showCommand)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    WNDCLASSEXW wc{ sizeof(wc) };
    wc.lpfnWndProc   = WindowProc;
    wc.hInstance     = instance;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"DX12RimLightWindow";
    RegisterClassExW(&wc);

    RECT rc{ 0, 0, 1280, 720 };
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"DX12 リムライト", WS_OVERLAPPEDWINDOW,
                                CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
                                nullptr, nullptr, instance, nullptr);
    if (!hwnd)
    {
        throw std::runtime_error("CreateWindowEx failed");
    }

    RimLightApp app;
    app.Initialize(hwnd);

    WindowState state;
    state.hwnd = hwnd;
    state.app  = &app;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&state));
    ShowWindow(hwnd, showCommand);

    for (;;)
    {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
        {
            if (message.message == WM_QUIT)
            {
                return static_cast<int>(message.wParam);
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }

        if (IsIconic(hwnd))
        {
            WaitMessage(); // 最小化中は描画せずに待つ
            continue;
        }
        if (state.resized)
        {
            state.resized = false;
            RECT client{};
            GetClientRect(hwnd, &client);
            app.Resize(client.right, client.bottom);
        }
        app.Render();
    }
}

int WINAPI wWinMain(_In_ HINSTANCE instance, _In_opt_ HINSTANCE, _In_ PWSTR, _In_ int showCommand)
{
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) // PNG の展開（WIC）に必要
    {
        return 1;
    }
    int exitCode = 1;
    try
    {
        exitCode = Run(instance, showCommand);
    }
    catch (const std::exception& e)
    {
        wchar_t message[2048]{};
        MultiByteToWideChar(CP_UTF8, 0, e.what(), -1, message, static_cast<int>(std::size(message)) - 1);
        MessageBoxW(nullptr, message, L"DX12_RimLight", MB_OK | MB_ICONERROR);
    }
    CoUninitialize();
    return exitCode;
}
