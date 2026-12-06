#include "d3d11makoscaler.h"

#include <SDL.h>

#include <algorithm>

bool D3D11MakoScaler::initialize(ID3D11Device* device, bool tenBit, int sharpness)
{
    // Match the stream's precision so the intermediate doesn't add banding
    m_SourceFormat = tenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;

    if (!loadPixelShader(device, "d3d11_mako_scaler_pixel.fxc", m_Shader) ||
            !loadPixelShader(device, "d3d11_mako_scaler_dither_pixel.fxc", m_DitherShader)) {
        return false;
    }

    // MAKO stores sharpness as 0.0-1.0
    m_Constants.sharpness = std::clamp(sharpness, 0, 100) / 100.0f;
    m_Constants.ditherLevels = 255.0f;

    D3D11_BUFFER_DESC constDesc = {};
    constDesc.ByteWidth = sizeof(ConstBuf);
    constDesc.Usage = D3D11_USAGE_DEFAULT;
    constDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;

    D3D11_SUBRESOURCE_DATA constData = {};
    constData.pSysMem = &m_Constants;

    HRESULT hr = device->CreateBuffer(&constDesc, &constData, &m_ConstantBuffer);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "ID3D11Device::CreateBuffer() failed for the MAKO Scaler constants: %x",
                     hr);
        return false;
    }

    return true;
}

bool D3D11MakoScaler::configureOutput(ID3D11Device*, ID3D11DeviceContext* context)
{
    // The intermediate holds exactly the stream, and the pass draws straight
    // into the destination rectangle, so there is nothing else to allocate.
    m_Constants.sizes[0] = (float)m_Source.width;
    m_Constants.sizes[1] = (float)m_Source.height;
    m_Constants.sizes[2] = (float)m_DstWidth;
    m_Constants.sizes[3] = (float)m_DstHeight;
    m_Constants.dstOffset[0] = m_DstX;
    m_Constants.dstOffset[1] = m_DstY;

    context->UpdateSubresource(m_ConstantBuffer.Get(), 0, nullptr, &m_Constants, 0, 0);
    return true;
}

void D3D11MakoScaler::scale(ID3D11DeviceContext* context, ID3D11RenderTargetView* target,
                            bool, bool dither, float ditherLevels,
                            const D3D11_VIEWPORT& fullViewport)
{
    // The display's depth can change while streaming, and PQ frames use their own
    if (dither && ditherLevels != m_Constants.ditherLevels) {
        m_Constants.ditherLevels = ditherLevels;
        context->UpdateSubresource(m_ConstantBuffer.Get(), 0, nullptr, &m_Constants, 0, 0);
    }

    // Binding the back buffer first releases the source texture's output binding
    context->OMSetRenderTargets(1, &target, nullptr);
    context->RSSetViewports(1, &m_DestinationViewport);
    context->PSSetShader(dither ? m_DitherShader.Get() : m_Shader.Get(), nullptr, 0);
    context->PSSetConstantBuffers(2, 1, m_ConstantBuffer.GetAddressOf());
    context->PSSetShaderResources(0, 1, m_Source.srv.GetAddressOf());
    drawQuad(context);

    // Unbind the intermediate so the next frame can render into it
    ID3D11ShaderResourceView* nullSrv = nullptr;
    context->PSSetShaderResources(0, 1, &nullSrv);
    context->RSSetViewports(1, &fullViewport);
}
