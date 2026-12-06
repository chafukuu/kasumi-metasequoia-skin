#pragma once

#include "ClipContext.hpp"
#include "IRenderer.hpp"
#include <d3d11.h>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <wrl/client.h>

namespace Live2D
{
namespace V2
{

class Moc;

class D3DRenderer : public IRenderer
{
  public:
    D3DRenderer(Moc *moc, int textureCount);
    ~D3DRenderer() override;

    bool Initialize(Microsoft::WRL::ComPtr<ID3D11Device> device,
                    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context);
    bool LoadTextures(const std::vector<std::wstring> &paths);
    void SetRenderTarget(ID3D11RenderTargetView *target, int width, int height);

    bool IsVulkan() const override { return false; }
    void PreDraw(Moc *moc) override;
    void Draw(Moc *moc) override;
    void SetMatrix(const float matrix[16]) override;
    void Resize(int width, int height) override;

  private:
    struct DrawObject
    {
        Microsoft::WRL::ComPtr<ID3D11Buffer> vertices;
        Microsoft::WRL::ComPtr<ID3D11Buffer> indices;
        int indexCount = 0;
    };

    struct Constants
    {
        std::array<float, 16> mvp{};
        std::array<float, 16> clip{};
        std::array<float, 4> channel{};
        std::array<float, 4> base{};
        std::array<float, 4> screen{};
        std::array<float, 4> multiply{};
        std::array<float, 4> flags{};
    };

    bool CreateShaders();
    bool CreateMaskTarget();
    bool CreateTexture(const std::wstring &path, int index);
    void FindClips(Moc *moc);
    void CalcClipBounds(Moc *moc, ClipContext &clip);
    void LayoutClips(int activeCount);
    void BuildClipMatrix(ClipContext &clip, bool forMask);
    void SetBlend(int composition, bool maskPass);
    void DrawDrawable(Moc *moc, int index, bool maskPass, const std::array<float, 16> &clipMatrix,
                      int channel, bool clipped);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertexShader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pixelShader_;
    Microsoft::WRL::ComPtr<ID3D11InputLayout> inputLayout_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constantsBuffer_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> normalBlend_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> screenBlend_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> multiplyBlend_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizer_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depthStencil_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> maskTexture_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> maskTarget_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> maskSrv_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> renderTarget_;
    std::vector<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>> textures_;
    std::vector<DrawObject> drawObjects_;
    std::vector<float> verticesScratch_;
    std::vector<std::unique_ptr<ClipContext>> clips_;
    std::vector<ClipContext *> drawableClips_;
    std::array<float, 16> matrix_{};
    int width_ = 1;
    int height_ = 1;
    bool clipsInitialized_ = false;
};

} // namespace V2
} // namespace Live2D
