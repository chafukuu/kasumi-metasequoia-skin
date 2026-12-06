#include "D3DRenderer.hpp"
#include "Drawable.hpp"
#include "Moc.hpp"

#include <d3dcompiler.h>
#include <wincodec.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <wrl/client.h>

namespace Live2D
{
namespace V2
{
namespace
{
constexpr int kMaskSize = 1024;
constexpr int kChannelCount = 4;

Microsoft::WRL::ComPtr<ID3D11Buffer> CreateBuffer(ID3D11Device *device, const void *data, UINT size,
                                                  UINT bindFlags, D3D11_USAGE usage, UINT cpuAccess)
{
    D3D11_BUFFER_DESC description{};
    description.ByteWidth = size;
    description.Usage = usage;
    description.BindFlags = bindFlags;
    description.CPUAccessFlags = cpuAccess;
    D3D11_SUBRESOURCE_DATA initial{};
    initial.pSysMem = data;
    initial.SysMemPitch = size;
    Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
    if (FAILED(device->CreateBuffer(&description, data ? &initial : nullptr, buffer.GetAddressOf())))
        return {};
    return buffer;
}

bool CompileShader(const char *source, const char *entry, const char *target, ID3DBlob **code,
                   ID3DBlob **errors)
{
    UINT flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
    const HRESULT result = D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr, entry, target,
                                      flags, 0, code, errors);
    return SUCCEEDED(result);
}

const char *kVertexShader = R"hlsl(
cbuffer Constants : register(b0) {
    float4x4 mvp;
    float4x4 clipMatrix;
    float4 channel;
    float4 baseColor;
    float4 screenColor;
    float4 multiplyColor;
    float4 flags;
};
struct VSInput {
    float2 position : POSITION;
    float2 uv : TEXCOORD0;
};
struct VSOutput {
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD0;
    float4 clipPosition : TEXCOORD1;
};
VSOutput main(VSInput input) {
    VSOutput output;
    float4 position = float4(input.position, 0.0, 1.0);
    output.position = mul(mvp, position);
    output.clipPosition = mul(clipMatrix, position);
    // Cubism's mesh UVs are bottom-up; WIC uploads the atlas top row first.
    output.uv = float2(input.uv.x, 1.0 - input.uv.y);
    return output;
}
)hlsl";

const char *kPixelShader = R"hlsl(
cbuffer Constants : register(b0) {
    float4x4 mvp;
    float4x4 clipMatrix;
    float4 channel;
    float4 baseColor;
    float4 screenColor;
    float4 multiplyColor;
    float4 flags;
};
Texture2D modelTexture : register(t0);
Texture2D maskTexture : register(t1);
SamplerState linearSampler : register(s0);
float4 main(float4 position : SV_POSITION, float2 uv : TEXCOORD0,
            float4 clipPosition : TEXCOORD1) : SV_Target {
    float4 color = modelTexture.Sample(linearSampler, uv);
    if (flags.x > 0.5) {
        float inside = step(-1.0, clipPosition.x) * step(-1.0, clipPosition.y) *
                       step(clipPosition.x, 1.0) * step(clipPosition.y, 1.0);
        return channel * color.a * inside;
    }
    color.rgb *= color.a;
    color.rgb *= multiplyColor.rgb;
    color.rgb += screenColor.rgb - color.rgb * screenColor.rgb;
    color *= baseColor;
    if (flags.y > 0.5) {
        float2 maskUv = float2(clipPosition.x, 1.0 - clipPosition.y) / clipPosition.w;
        float4 mask = maskTexture.Sample(linearSampler, maskUv);
        color *= dot(mask, channel);
    }
    return color;
}
)hlsl";

ClipContext *FindSameClip(std::vector<std::unique_ptr<ClipContext>> &clips, const int *masks, int maskCount)
{
    for (auto &clip : clips)
    {
        if (clip->mClippingMaskDrawIndexList.size() != static_cast<size_t>(maskCount))
            continue;
        int matches = 0;
        for (int existing : clip->mClippingMaskDrawIndexList)
            for (int index = 0; index < maskCount; ++index)
                if (existing == masks[index])
                {
                    ++matches;
                    break;
                }
        if (matches == maskCount)
            return clip.get();
    }
    return nullptr;
}
} // namespace

D3DRenderer::D3DRenderer(Moc *moc, int textureCount) : textures_(static_cast<size_t>(textureCount))
{
    const int count = moc->GetDrawableCount();
    drawObjects_.resize(static_cast<size_t>(count));
    drawableClips_.assign(static_cast<size_t>(count), nullptr);
}

D3DRenderer::~D3DRenderer() = default;

bool D3DRenderer::Initialize(Microsoft::WRL::ComPtr<ID3D11Device> device,
                             Microsoft::WRL::ComPtr<ID3D11DeviceContext> context)
{
    if (!device || !context)
        return false;
    device_ = std::move(device);
    context_ = std::move(context);
    if (!CreateShaders() || !CreateMaskTarget())
        return false;

    Microsoft::WRL::ComPtr<ID3D10Blob> vertexCode;
    Microsoft::WRL::ComPtr<ID3D10Blob> errors;
    if (!CompileShader(kVertexShader, "main", "vs_5_0", vertexCode.GetAddressOf(), errors.GetAddressOf()))
        return false;
    D3D11_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (FAILED(device_->CreateInputLayout(layout, ARRAYSIZE(layout), vertexCode->GetBufferPointer(),
                                           vertexCode->GetBufferSize(), inputLayout_.ReleaseAndGetAddressOf())))
        return false;
    return true;
}

bool D3DRenderer::CreateShaders()
{
    Microsoft::WRL::ComPtr<ID3D10Blob> vertexCode;
    Microsoft::WRL::ComPtr<ID3D10Blob> pixelCode;
    Microsoft::WRL::ComPtr<ID3D10Blob> errors;
    if (!CompileShader(kVertexShader, "main", "vs_5_0", vertexCode.GetAddressOf(), errors.GetAddressOf()) ||
        !CompileShader(kPixelShader, "main", "ps_5_0", pixelCode.GetAddressOf(), errors.GetAddressOf()))
        return false;
    if (FAILED(device_->CreateVertexShader(vertexCode->GetBufferPointer(), vertexCode->GetBufferSize(), nullptr,
                                           vertexShader_.ReleaseAndGetAddressOf())) ||
        FAILED(device_->CreatePixelShader(pixelCode->GetBufferPointer(), pixelCode->GetBufferSize(), nullptr,
                                          pixelShader_.ReleaseAndGetAddressOf())))
        return false;

    constantsBuffer_ = CreateBuffer(device_.Get(), nullptr, sizeof(Constants), D3D11_BIND_CONSTANT_BUFFER,
                                    D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
    D3D11_SAMPLER_DESC sampler{};
    sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.MaxLOD = D3D11_FLOAT32_MAX;
    if (!constantsBuffer_ || FAILED(device_->CreateSamplerState(&sampler, sampler_.ReleaseAndGetAddressOf())))
        return false;

    auto makeBlend = [&](D3D11_BLEND source, D3D11_BLEND destination, D3D11_BLEND sourceAlpha,
                         D3D11_BLEND destinationAlpha, ID3D11BlendState **output) {
        D3D11_BLEND_DESC description{};
        description.RenderTarget[0].BlendEnable = TRUE;
        description.RenderTarget[0].SrcBlend = source;
        description.RenderTarget[0].DestBlend = destination;
        description.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        description.RenderTarget[0].SrcBlendAlpha = sourceAlpha;
        description.RenderTarget[0].DestBlendAlpha = destinationAlpha;
        description.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        description.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        return SUCCEEDED(device_->CreateBlendState(&description, output));
    };
    if (!makeBlend(D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA,
                   normalBlend_.ReleaseAndGetAddressOf()) ||
        !makeBlend(D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_ONE,
                   screenBlend_.ReleaseAndGetAddressOf()) ||
        !makeBlend(D3D11_BLEND_DEST_COLOR, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_ZERO, D3D11_BLEND_ONE,
                   multiplyBlend_.ReleaseAndGetAddressOf()))
        return false;

    D3D11_RASTERIZER_DESC rasterizer{};
    rasterizer.FillMode = D3D11_FILL_SOLID;
    rasterizer.CullMode = D3D11_CULL_NONE;
    rasterizer.DepthClipEnable = TRUE;
    D3D11_DEPTH_STENCIL_DESC depth{};
    depth.DepthEnable = FALSE;
    depth.StencilEnable = FALSE;
    return SUCCEEDED(device_->CreateRasterizerState(&rasterizer, rasterizer_.ReleaseAndGetAddressOf())) &&
           SUCCEEDED(device_->CreateDepthStencilState(&depth, depthStencil_.ReleaseAndGetAddressOf()));
}

bool D3DRenderer::CreateMaskTarget()
{
    D3D11_TEXTURE2D_DESC description{};
    description.Width = kMaskSize;
    description.Height = kMaskSize;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    if (FAILED(device_->CreateTexture2D(&description, nullptr, texture.GetAddressOf())) ||
        FAILED(device_->CreateRenderTargetView(texture.Get(), nullptr, maskTarget_.ReleaseAndGetAddressOf())) ||
        FAILED(device_->CreateShaderResourceView(texture.Get(), nullptr, maskSrv_.ReleaseAndGetAddressOf())))
        return false;
    maskTexture_ = texture;
    return true;
}

bool D3DRenderer::CreateTexture(const std::wstring &path, int index)
{
    Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.GetAddressOf()))) ||
        FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                  WICDecodeMetadataCacheOnDemand, decoder.GetAddressOf())) ||
        FAILED(decoder->GetFrame(0, frame.GetAddressOf())) ||
        FAILED(factory->CreateFormatConverter(converter.GetAddressOf())) ||
        FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                                     nullptr, 0.0, WICBitmapPaletteTypeCustom)))
        return false;

    UINT width = 0;
    UINT height = 0;
    if (FAILED(frame->GetSize(&width, &height)) || !width || !height || width > 8192 || height > 8192)
        return false;
    const UINT rowPitch = width * 4;
    std::vector<BYTE> pixels(static_cast<size_t>(rowPitch) * height);
    if (FAILED(converter->CopyPixels(nullptr, rowPitch, static_cast<UINT>(pixels.size()), pixels.data())))
        return false;

    D3D11_TEXTURE2D_DESC description{};
    description.Width = width;
    description.Height = height;
    description.MipLevels = 0;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    description.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
    if (FAILED(device_->CreateTexture2D(&description, nullptr, texture.GetAddressOf())) ||
        FAILED(device_->CreateShaderResourceView(texture.Get(), nullptr, view.GetAddressOf())))
        return false;
    context_->UpdateSubresource(texture.Get(), 0, nullptr, pixels.data(), rowPitch, 0);
    context_->GenerateMips(view.Get());
    textures_[static_cast<size_t>(index)] = view;
    return true;
}

bool D3DRenderer::LoadTextures(const std::vector<std::wstring> &paths)
{
    if (!device_ || !context_)
        return false;
    bool loaded = true;
    for (size_t index = 0; index < paths.size() && index < textures_.size(); ++index)
        loaded = CreateTexture(paths[index], static_cast<int>(index)) && loaded;
    return loaded;
}

void D3DRenderer::SetRenderTarget(ID3D11RenderTargetView *target, int width, int height)
{
    renderTarget_ = target;
    width_ = (std::max)(width, 1);
    height_ = (std::max)(height, 1);
}

void D3DRenderer::SetMatrix(const float matrix[16])
{
    std::memcpy(matrix_.data(), matrix, sizeof(matrix_));
}

void D3DRenderer::Resize(int width, int height)
{
    width_ = (std::max)(width, 1);
    height_ = (std::max)(height, 1);
}

void D3DRenderer::FindClips(Moc *moc)
{
    clipsInitialized_ = true;
    const int count = moc->GetDrawableCount();
    drawableClips_.assign(static_cast<size_t>(count), nullptr);
    for (int index = 0; index < count; ++index)
    {
        DrawObject &object = drawObjects_[static_cast<size_t>(index)];
        const int vertexCount = moc->GetDrawableVertexCount(index);
        const int indexCount = moc->GetDrawableVertexIndexCount(index);
        if (vertexCount > 0 && indexCount > 0)
        {
            object.vertices = CreateBuffer(device_.Get(), nullptr,
                                           static_cast<UINT>(vertexCount * 4 * sizeof(float)),
                                           D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
            object.indices = CreateBuffer(device_.Get(), moc->GetDrawableVertexIndices(index),
                                          static_cast<UINT>(indexCount * sizeof(uint16_t)), D3D11_BIND_INDEX_BUFFER,
                                          D3D11_USAGE_IMMUTABLE, 0);
            object.indexCount = indexCount;
        }
    }
    for (int index = 0; index < count; ++index)
    {
        int maskCount = 0;
        const int *masks = moc->GetDrawableMasks(index, maskCount);
        if (!maskCount)
            continue;
        ClipContext *clip = FindSameClip(clips_, masks, maskCount);
        if (!clip)
        {
            clips_.push_back(std::make_unique<ClipContext>());
            clip = clips_.back().get();
        }
        for (int maskIndex = 0; maskIndex < maskCount; ++maskIndex)
        {
            const int mask = masks[maskIndex];
            if (std::find(clip->mClippingMaskDrawIndexList.begin(), clip->mClippingMaskDrawIndexList.end(), mask) ==
                clip->mClippingMaskDrawIndexList.end())
                clip->mClippingMaskDrawIndexList.push_back(mask);
        }
        clip->mClippedDrawIndexList.push_back(index);
        drawableClips_[static_cast<size_t>(index)] = clip;
    }
}

void D3DRenderer::CalcClipBounds(Moc *moc, ClipContext &clip)
{
    float minimumX = 0.0f;
    float minimumY = 0.0f;
    float maximumX = 0.0f;
    float maximumY = 0.0f;
    int valid = 0;
    for (int index : clip.mClippedDrawIndexList)
    {
        if (!moc->IsDrawableAvailable(index))
            continue;
        const int vertexCount = moc->GetDrawableVertexCount(index);
        if (vertexCount < 1)
            continue;
        ++valid;
        const float *points = moc->GetDrawableVertices(index);
        for (int vertex = 0; vertex < vertexCount; ++vertex)
        {
            const float x = points[vertex * 2];
            const float y = points[vertex * 2 + 1];
            minimumX = (std::min)(minimumX, x);
            minimumY = (std::min)(minimumY, y);
            maximumX = (std::max)(maximumX, x);
            maximumY = (std::max)(maximumY, y);
        }
    }
    clip.mIsUsing = valid > 0;
    clip.mAllClippedDrawRect = {minimumX, minimumY, maximumX - minimumX, maximumY - minimumY};
}

void D3DRenderer::LayoutClips(int activeCount)
{
    int index = 0;
    for (int channel = 0; channel < kChannelCount; ++channel)
    {
        const int count = activeCount / kChannelCount + (channel < activeCount % kChannelCount ? 1 : 0);
        for (int item = 0; item < count; ++item)
        {
            while (index < static_cast<int>(clips_.size()) && !clips_[static_cast<size_t>(index)]->mIsUsing)
                ++index;
            if (index >= static_cast<int>(clips_.size()))
                return;
            ClipContext &clip = *clips_[static_cast<size_t>(index++)];
            clip.mLayoutChannelNo = channel;
            if (count == 1)
                clip.mLayoutBounds = {0.0f, 0.0f, 1.0f, 1.0f};
            else if (count == 2)
                clip.mLayoutBounds = {item * 0.5f, 0.0f, 0.5f, 1.0f};
            else if (count <= 4)
                clip.mLayoutBounds = {(item % 2) * 0.5f, (item / 2) * 0.5f, 0.5f, 0.5f};
            else if (count <= 9)
                clip.mLayoutBounds = {(item % 3) / 3.0f, (item / 3) / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f};
        }
    }
}

void D3DRenderer::BuildClipMatrix(ClipContext &clip, bool forMask)
{
    auto &out = forMask ? clip.mMatrixForMask : clip.mMatrixForDraw;
    out.fill(0.0f);
    const float bx = clip.mLayoutBounds[0];
    const float by = clip.mLayoutBounds[1];
    const float bw = clip.mLayoutBounds[2];
    const float bh = clip.mLayoutBounds[3];
    const float cx = clip.mAllClippedDrawRect[0];
    const float cy = clip.mAllClippedDrawRect[1];
    const float cw = clip.mAllClippedDrawRect[2];
    const float ch = clip.mAllClippedDrawRect[3];
    if (cw <= 0.0f || ch <= 0.0f)
    {
        out[0] = out[5] = out[10] = out[15] = 1.0f;
        return;
    }
    const float paddingX = cw * 0.05f;
    const float paddingY = ch * 0.05f;
    const float sx = bw / (cw + paddingX * 2.0f);
    const float sy = bh / (ch + paddingY * 2.0f);
    if (forMask)
    {
        out[0] = sx * 2.0f;
        out[5] = sy * 2.0f;
        out[10] = 1.0f;
        out[12] = -1.0f + bx * 2.0f - sx * 2.0f * (cx - paddingX);
        out[13] = -1.0f + by * 2.0f - sy * 2.0f * (cy - paddingY);
    }
    else
    {
        out[0] = sx;
        out[5] = sy;
        out[10] = 1.0f;
        out[12] = bx - sx * (cx - paddingX);
        out[13] = by - sy * (cy - paddingY);
    }
    out[15] = 1.0f;
}

void D3DRenderer::SetBlend(int composition, bool maskPass)
{
    ID3D11BlendState *state = normalBlend_.Get();
    if (!maskPass && composition == 1)
        state = screenBlend_.Get();
    else if (!maskPass && composition == 2)
        state = multiplyBlend_.Get();
    const float factor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    context_->OMSetBlendState(state, factor, 0xffffffff);
}

void D3DRenderer::DrawDrawable(Moc *moc, int index, bool maskPass, const std::array<float, 16> &clipMatrix,
                               int channel, bool clipped)
{
    DrawObject &object = drawObjects_[static_cast<size_t>(index)];
    const int vertexCount = moc->GetDrawableVertexCount(index);
    const int indexCount = moc->GetDrawableVertexIndexCount(index);
    if (!object.vertices || !object.indices || vertexCount <= 0 || indexCount <= 0)
        return;
    const float *positions = moc->GetDrawableVertices(index);
    const float *uvs = moc->GetDrawableVertexUvs(index);
    verticesScratch_.resize(static_cast<size_t>(vertexCount) * 4);
    for (int vertex = 0; vertex < vertexCount; ++vertex)
    {
        verticesScratch_[vertex * 4] = positions[vertex * 2];
        verticesScratch_[vertex * 4 + 1] = positions[vertex * 2 + 1];
        verticesScratch_[vertex * 4 + 2] = uvs[vertex * 2];
        verticesScratch_[vertex * 4 + 3] = uvs[vertex * 2 + 1];
    }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(object.vertices.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
        return;
    std::memcpy(mapped.pData, verticesScratch_.data(), verticesScratch_.size() * sizeof(float));
    context_->Unmap(object.vertices.Get(), 0);

    Constants constants{};
    std::memcpy(constants.mvp.data(), maskPass ? clipMatrix.data() : matrix_.data(), sizeof(constants.mvp));
    std::memcpy(constants.clip.data(), clipMatrix.data(), sizeof(constants.clip));
    constants.channel = {channel == 0 ? 1.0f : 0.0f, channel == 1 ? 1.0f : 0.0f,
                         channel == 2 ? 1.0f : 0.0f, channel == 3 ? 1.0f : 0.0f};
    if (maskPass)
    {
        constants.base = {1.0f, 1.0f, 1.0f, 1.0f};
        constants.flags = {1.0f, 0.0f, 0.0f, 0.0f};
    }
    else
    {
        const float opacity = moc->GetDrawableOpacity(index);
        const auto &screen = moc->GetDrawableScreenColor(index);
        const auto &multiply = moc->GetDrawableMultiplyColor(index);
        constants.base = {opacity, opacity, opacity, opacity};
        constants.screen = screen;
        constants.multiply = multiply;
        constants.flags = {0.0f, clipped ? 1.0f : 0.0f, 0.0f, 0.0f};
    }
    D3D11_MAPPED_SUBRESOURCE constantsMapped{};
    if (FAILED(context_->Map(constantsBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &constantsMapped)))
        return;
    std::memcpy(constantsMapped.pData, &constants, sizeof(constants));
    context_->Unmap(constantsBuffer_.Get(), 0);

    ID3D11ShaderResourceView *textures[2] = {nullptr, maskSrv_.Get()};
    const int textureIndex = moc->GetDrawableTextureIndex(index);
    if (textureIndex >= 0 && static_cast<size_t>(textureIndex) < textures_.size())
        textures[0] = textures_[static_cast<size_t>(textureIndex)].Get();
    context_->PSSetShaderResources(0, 2, textures);
    SetBlend(moc->GetDrawableColorComposition(index), maskPass);
}

void D3DRenderer::PreDraw(Moc *moc)
{
    if (!renderTarget_)
        return;
    context_->IASetInputLayout(inputLayout_.Get());
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vertexShader_.Get(), nullptr, 0);
    context_->PSSetShader(pixelShader_.Get(), nullptr, 0);
    context_->VSSetConstantBuffers(0, 1, constantsBuffer_.GetAddressOf());
    context_->PSSetConstantBuffers(0, 1, constantsBuffer_.GetAddressOf());
    context_->PSSetSamplers(0, 1, sampler_.GetAddressOf());
    context_->RSSetState(rasterizer_.Get());
    context_->OMSetDepthStencilState(depthStencil_.Get(), 0);
    if (!clipsInitialized_)
        FindClips(moc);
    int activeCount = 0;
    for (auto &clip : clips_)
    {
        CalcClipBounds(moc, *clip);
        if (clip->mIsUsing)
            ++activeCount;
    }
    if (!activeCount)
        return;

    context_->OMSetRenderTargets(1, maskTarget_.GetAddressOf(), nullptr);
    D3D11_VIEWPORT maskViewport{0.0f, 0.0f, static_cast<float>(kMaskSize), static_cast<float>(kMaskSize), 0.0f, 1.0f};
    context_->RSSetViewports(1, &maskViewport);
    const float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    context_->ClearRenderTargetView(maskTarget_.Get(), clear);
    LayoutClips(activeCount);
    for (auto &clip : clips_)
    {
        if (!clip->mIsUsing)
            continue;
        BuildClipMatrix(*clip, true);
        BuildClipMatrix(*clip, false);
        for (int index : clip->mClippingMaskDrawIndexList)
        {
            if (moc->IsDrawableParamOutside(index))
                continue;
            DrawObject &object = drawObjects_[static_cast<size_t>(index)];
            if (!object.vertices || !object.indices)
                continue;
            UINT stride = 4 * sizeof(float);
            UINT offset = 0;
            ID3D11Buffer *vertexBuffer = object.vertices.Get();
            ID3D11Buffer *indexBuffer = object.indices.Get();
            context_->IASetVertexBuffers(0, 1, &vertexBuffer, &stride, &offset);
            context_->IASetIndexBuffer(indexBuffer, DXGI_FORMAT_R16_UINT, 0);
            DrawDrawable(moc, index, true, clip->mMatrixForMask, clip->mLayoutChannelNo, false);
            context_->DrawIndexed(object.indexCount, 0, 0);
        }
    }
    context_->OMSetRenderTargets(1, renderTarget_.GetAddressOf(), nullptr);
    D3D11_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
    context_->RSSetViewports(1, &viewport);
}

void D3DRenderer::Draw(Moc *moc)
{
    if (!renderTarget_)
        return;
    context_->IASetInputLayout(inputLayout_.Get());
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vertexShader_.Get(), nullptr, 0);
    context_->PSSetShader(pixelShader_.Get(), nullptr, 0);
    context_->VSSetConstantBuffers(0, 1, constantsBuffer_.GetAddressOf());
    context_->PSSetConstantBuffers(0, 1, constantsBuffer_.GetAddressOf());
    context_->PSSetSamplers(0, 1, sampler_.GetAddressOf());
    context_->RSSetState(rasterizer_.Get());
    context_->OMSetDepthStencilState(depthStencil_.Get(), 0);
    D3D11_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
    context_->RSSetViewports(1, &viewport);

    int count = 0;
    const int *sequence = moc->GetRenderSequence(count);
    for (int item = 0; item < count; ++item)
    {
        const int index = sequence[item];
        DrawObject &object = drawObjects_[static_cast<size_t>(index)];
        if (!object.vertices || !object.indices)
            continue;
        UINT stride = 4 * sizeof(float);
        UINT offset = 0;
        ID3D11Buffer *vertexBuffer = object.vertices.Get();
        ID3D11Buffer *indexBuffer = object.indices.Get();
        context_->IASetVertexBuffers(0, 1, &vertexBuffer, &stride, &offset);
        context_->IASetIndexBuffer(indexBuffer, DXGI_FORMAT_R16_UINT, 0);
        ClipContext *clip = drawableClips_[static_cast<size_t>(index)];
        const std::array<float, 16> identity{1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                                             0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f};
        DrawDrawable(moc, index, false, clip ? clip->mMatrixForDraw : identity, clip ? clip->mLayoutChannelNo : 0,
                     clip != nullptr);
        context_->DrawIndexed(object.indexCount, 0, 0);
    }
}

} // namespace V2
} // namespace Live2D
