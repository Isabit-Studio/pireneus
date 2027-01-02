#ifndef _DX12_POOL_H_
#define _DX12_POOL_H_

// Video memory for textures, buffers and ray tracing structures that come and go while the game runs : parts of large
// heaps, which cost nothing to take. A resource with a heap of its own takes Direct3D half a millisecond to create, and
// Windows may make the next frame wait for it, ten times longer. d3d12.h comes first.

void dx12_pool_open(ID3D12Device* device);
void dx12_pool_close(void); // everything must have been released

// For the GPU only, and not a render target. Its memory isn't cleared. NULL on failure. To be released by
// dx12_pool_release() alone : its memory would be lost.
ID3D12Resource* dx12_pool_create(const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state);

// Any object : if it was created here, its memory is free again. The GPU must be done with it.
void dx12_pool_release(IUnknown* object);

#endif // _DX12_POOL_H_
