/* The DXVK side of the driver, free of DDI headers. */
#ifndef GARNET_BACKEND_H
#define GARNET_BACKEND_H
struct garnet_umd_runtime;
struct ID3D11Device5;
struct ID3D11DeviceContext4;
/* rt NULL: Turnip opens its own D3DKMT device. rt->device NULL: caps probe without a GPU. */
HRESULT backend(garnet_umd_runtime *rt, ID3D11Device5 **dev, ID3D11DeviceContext4 **ctx);
/* Returns once everything recorded so far has been submitted to the kernel context, not when the GPU is done. */
void backendSubmit(ID3D11DeviceContext4 *ctx);
/* The next CreateTexture2D of this thread uses an allocation of the D3D runtime. */
struct BackendSurface {
    BackendSurface(unsigned allocation, unsigned pitch, unsigned long long bytes, bool opened, bool primary);
    ~BackendSurface();
    BackendSurface(const BackendSurface&)=delete;
private:
    alignas(8) unsigned char m_data[32];
};
#endif
