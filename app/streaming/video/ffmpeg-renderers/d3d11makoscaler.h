#pragma once

#include "d3d11upscaler.h"

// MAKO's open spatial scaler: one pass that reconstructs the stream-sized RGB
// with a sharpened cubic filter, limits ringing near high-contrast edges and
// adds bounded sharpening, straight into the back buffer.
class D3D11MakoScaler : public D3D11Upscaler
{
public:
    // Loads the shaders. Sharpness is the 0-100 setting.
    bool initialize(ID3D11Device* device, bool tenBit, int sharpness);

    const char* name() const override { return "MAKO"; }
    bool handlesPq() const override { return true; }
    void scale(ID3D11DeviceContext* context, ID3D11RenderTargetView* target,
                 bool pq, bool dither, float ditherLevels,
                 const D3D11_VIEWPORT& fullViewport) override;

protected:
    bool configureOutput(ID3D11Device* device, ID3D11DeviceContext* context) override;

private:
    // Mirrors MAKO_CONST_BUF in d3d11_mako_scaler_pixel.hlsl
    struct ConstBuf {
        float sizes[4];
        float sharpness;
        float ditherLevels;
        int32_t dstOffset[2];
    };
    static_assert(sizeof(ConstBuf) % 16 == 0, "Constant buffer sizes must be a multiple of 16");

    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_Shader;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_DitherShader;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_ConstantBuffer;

    ConstBuf m_Constants = {};
};
