// Checks the raw motion shaders without the game: a camera that moves and turns over a sloped surface, plus a
// square that moves by itself. Compares what copy_velocity + prep write with motion worked out on the CPU.
// Usage: raw_motion_test.exe [warp]
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <shader_prep.h>
#include "../src/shader_copy_velocity.h"

static const uint32_t TW = 200, TH = 112, VX = 8, VY = 4, W = 180, H = 100;   // textures, and the view inside them
static ID3D12Device *dev; static ID3D12CommandQueue *queue; static ID3D12CommandAllocator *alloc; static ID3D12GraphicsCommandList *cl;
static ID3D12Fence *fence; static UINT64 value;
static void check(HRESULT hr, const char *what) { if (FAILED(hr)) { printf("FAILED: %s 0x%08lX\n", what, static_cast<unsigned long>(hr)); exit(2); } }
static void submit()
{
	check(cl->Close(), "Close");
	ID3D12CommandList *l[] = { cl };
	queue->ExecuteCommandLists(1, l);
	queue->Signal(fence, ++value);
	while (fence->GetCompletedValue() < value) Sleep(1);
	check(dev->GetDeviceRemovedReason(), "device removed");
	alloc->Reset(); cl->Reset(alloc, nullptr);
}
static ID3D12Resource *make(D3D12_HEAP_TYPE heap, uint64_t w, uint32_t h, DXGI_FORMAT f, D3D12_RESOURCE_STATES state, bool uav)
{
	D3D12_HEAP_PROPERTIES hp = {}; hp.Type = heap;
	D3D12_RESOURCE_DESC d = {};
	const bool buffer = f == DXGI_FORMAT_UNKNOWN;
	d.Dimension = buffer ? D3D12_RESOURCE_DIMENSION_BUFFER : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1; d.Format = f; d.SampleDesc.Count = 1;
	d.Layout = buffer ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN;
	d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
	ID3D12Resource *r = nullptr;
	check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)), "CreateCommittedResource");
	return r;
}
static void barrier(ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
	D3D12_RESOURCE_BARRIER x = {}; x.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
	cl->ResourceBarrier(1, &x);
}
static D3D12_TEXTURE_COPY_LOCATION at(ID3D12Resource *buf, DXGI_FORMAT f, UINT pitch)
{
	D3D12_TEXTURE_COPY_LOCATION l = {}; l.pResource = buf; l.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	l.PlacedFootprint.Footprint = { f, TW, TH, 1, pitch };
	return l;
}
static D3D12_TEXTURE_COPY_LOCATION at(ID3D12Resource *tex) { D3D12_TEXTURE_COPY_LOCATION l = {}; l.pResource = tex; l.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; return l; }
template <typename T> static ID3D12Resource *texture(const std::vector<T> &px, DXGI_FORMAT f)
{
	const UINT pitch = (TW * UINT(sizeof(T)) + 255) & ~255u;
	ID3D12Resource *up = make(D3D12_HEAP_TYPE_UPLOAD, uint64_t(pitch) * TH, 1, DXGI_FORMAT_UNKNOWN, D3D12_RESOURCE_STATE_GENERIC_READ, false);
	uint8_t *p; check(up->Map(0, nullptr, reinterpret_cast<void **>(&p)), "Map");
	for (uint32_t y = 0; y < TH; ++y) memcpy(p + y * pitch, &px[y * TW], TW * sizeof(T));
	up->Unmap(0, nullptr);
	ID3D12Resource *t = make(D3D12_HEAP_TYPE_DEFAULT, TW, TH, f, D3D12_RESOURCE_STATE_COPY_DEST, false);
	const auto d = at(t), s = at(up, f, pitch);
	cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
	barrier(t, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	return t;
}

typedef double M[4][4];   // row vectors, like Unreal
static void mul(const M a, const M b, M o) { M t; for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) { t[i][j] = 0; for (int k = 0; k < 4; ++k) t[i][j] += a[i][k] * b[k][j]; } memcpy(o, t, sizeof(M)); }
static double enc(double v) { return (v < 0 ? -1 : 1) * std::sqrt(std::fabs(v)) * std::sqrt(2.0) * (0.499 * 0.5) + 32767.0 / 65535.0; }   // UE's EncodeVelocityToTexture
static uint16_t un(double v) { return uint16_t(v * 65535 + 0.5); }
static double unhalf(uint16_t h) { const int e = (h >> 10) & 31; const double m = (h & 1023) / 1024.0, v = e == 0 ? std::ldexp(m, -14) : std::ldexp(1 + m, e - 15); return h & 0x8000 ? -v : v; }

struct px4 { uint16_t v[4]; };
struct px2 { uint16_t v[2]; };

int main(int argc, char **argv)
{
	bool collect = true, use_warp = false;
	for (int i = 1; i < argc; ++i) {
		if (strcmp(argv[i], "nocounts") == 0) collect = false;
		if (strcmp(argv[i], "warp") == 0) use_warp = true;
	}
	ID3D12Debug *debug = nullptr;
	if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
	IDXGIFactory4 *factory; check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "factory");
	IDXGIAdapter *warp = nullptr;
	if (use_warp) check(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), "warp");
	check(D3D12CreateDevice(warp, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)), "device");
	ID3D12InfoQueue *info = nullptr; dev->QueryInterface(IID_PPV_ARGS(&info));
	D3D12_COMMAND_QUEUE_DESC qd = {};
	check(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "queue");
	check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)), "allocator");
	check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&cl)), "list");
	check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");

	// Current camera at the origin, looking along +z. The previous one was turned and elsewhere.
	const double fx = 1.0, fy = 1.8, n = 10, yaw = 0.03;
	const M proj = { { fx, 0, 0, 0 }, { 0, fy, 0, 0 }, { 0, 0, 0, 1 }, { 0, 0, n, 0 } };        // reversed-Z, no far plane
	const M inv = { { 1 / fx, 0, 0, 0 }, { 0, 1 / fy, 0, 0 }, { 0, 0, 0, 1 / n }, { 0, 0, 1, 0 } };
	const M prev_view = { { std::cos(yaw), 0, -std::sin(yaw), 0 }, { 0, 1, 0, 0 }, { std::sin(yaw), 0, std::cos(yaw), 0 }, { 6, -4, 15, 1 } };
	M c2p; mul(inv, prev_view, c2p); mul(c2p, proj, c2p);

	std::vector<px4> velocity(TW * TH), color(TW * TH); std::vector<px2> dilated(TW * TH); std::vector<float> depth(TW * TH);
	std::vector<double> ex(TW * TH), ey(TW * TH);
	const double ox = 0.05, oy = -0.03;   // the square's own velocity
	uint32_t want_total = 0, want_written = 0, want_moving = 0;
	for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x)
	{
		const uint32_t i = (y + VY) * TW + x + VX;
		const double sx = (x + 0.5) / W * 2 - 1, sy = 1 - (y + 0.5) / H * 2, z = y < 20 ? 0 : 200 + 3.0 * x;   // the top is sky
		depth[i] = float(z == 0 ? 0 : n / z);
		const double w[3] = { z == 0 ? sx / fx : sx / fx * z, z == 0 ? sy / fy : sy / fy * z, z == 0 ? 1 : z };
		double q[4];   // previous clip position, straight from the world position (sky: a direction)
		for (int j = 0; j < 4; ++j) q[j] = w[0] * prev_view[0][j] + w[1] * prev_view[1][j] + w[2] * prev_view[2][j] + (z == 0 ? 0 : prev_view[3][j]);
		ex[i] = sx - q[0] * fx / q[2]; ey[i] = sy - q[1] * fy / q[2];
		const bool square = x >= 60 && x < 100 && y >= 40 && y < 80;
		if (square) { ex[i] = ox; ey[i] = oy; velocity[i] = { { un(enc(ox)), un(enc(oy)), 0, 0 } }; }
		dilated[i] = { { un(enc(ex[i])), un(enc(ey[i])) } };
		if (x % 8 == 0 && y % 8 == 0) { ++want_total; want_written += square; want_moving += std::hypot(ex[i] * W / 2, ey[i] * H / 2) > 0.5; }
	}

	ID3D12Resource *t_velocity = texture(velocity, DXGI_FORMAT_R16G16B16A16_UNORM), *t_color = texture(color, DXGI_FORMAT_R16G16B16A16_FLOAT),
		*t_dilated = texture(dilated, DXGI_FORMAT_R16G16_UNORM), *t_depth = texture(depth, DXGI_FORMAT_R32_FLOAT);
	const D3D12_RESOURCE_STATES UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	const DXGI_FORMAT of[] = { DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R16G16_FLOAT };
	ID3D12Resource *out[5]; for (int i = 0; i < 5; ++i) out[i] = make(D3D12_HEAP_TYPE_DEFAULT, TW, TH, of[i], UAV, true);
	ID3D12Resource *t_copy = make(D3D12_HEAP_TYPE_DEFAULT, TW, TH, DXGI_FORMAT_R16G16_UNORM, UAV, true);
	ID3D12Resource *counts = make(D3D12_HEAP_TYPE_DEFAULT, 256, 1, DXGI_FORMAT_UNKNOWN, UAV, true);

	ID3D12DescriptorHeap *heap; D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 12, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	check(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)), "heap");
	const UINT inc = dev->GetDescriptorHandleIncrementSize(hd.Type);
	const auto cpu = [&](UINT i) { auto h = heap->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(i) * inc; return h; };
	const auto gpu = [&](UINT i) { auto h = heap->GetGPUDescriptorHandleForHeapStart(); h.ptr += UINT64(i) * inc; return h; };
	dev->CreateShaderResourceView(t_velocity, nullptr, cpu(0)); dev->CreateUnorderedAccessView(t_copy, nullptr, nullptr, cpu(1));
	ID3D12Resource *in[5] = { t_color, t_color, t_dilated, t_depth, t_copy };
	for (UINT i = 0; i < 5; ++i) { dev->CreateShaderResourceView(in[i], nullptr, cpu(2 + i)); dev->CreateUnorderedAccessView(out[i], nullptr, nullptr, cpu(7 + i)); }

	const auto pipeline = [&](const unsigned char *code, size_t size) {
		ID3D12RootSignature *rs; ID3D12PipelineState *pso;
		check(dev->CreateRootSignature(0, code, size, IID_PPV_ARGS(&rs)), "root signature");
		D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {}; pd.pRootSignature = rs; pd.CS = { code, size };
		check(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)), "pipeline");
		cl->SetComputeRootSignature(rs); cl->SetPipelineState(pso);
	};
	cl->SetDescriptorHeaps(1, &heap);
	pipeline(g_shader_copy_velocity, sizeof(g_shader_copy_velocity));
	const uint32_t cs[2] = { TW, TH };
	cl->SetComputeRoot32BitConstants(0, 2, cs, 0); cl->SetComputeRootDescriptorTable(1, gpu(0));
	cl->Dispatch((TW + 7) / 8, (TH + 7) / 8, 1);
	barrier(t_copy, UAV, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

	struct { uint32_t view_min[2], view_size[2]; int32_t trans_off[2]; uint32_t flags, pad0, trans_max[2], out_shift[2]; float clip_to_prev[16]; } c = {};
	c.view_min[0] = VX; c.view_min[1] = VY; c.view_size[0] = W; c.view_size[1] = H; c.flags = 2 | 4 | 16 | (collect ? 32 : 0);
	for (int i = 0; i < 16; ++i) c.clip_to_prev[i] = float(c2p[i / 4][i % 4]);
	pipeline(g_shader_prep, sizeof(g_shader_prep));
	cl->SetComputeRoot32BitConstants(0, 28, &c, 0); cl->SetComputeRootDescriptorTable(1, gpu(2)); cl->SetComputeRootUnorderedAccessView(2, counts->GetGPUVirtualAddress());
	cl->Dispatch((W + 7) / 8, (H + 7) / 8, 1);

	const UINT pitch = (TW * 4 + 255) & ~255u;
	ID3D12Resource *rb = make(D3D12_HEAP_TYPE_READBACK, uint64_t(pitch) * TH + 256, 1, DXGI_FORMAT_UNKNOWN, D3D12_RESOURCE_STATE_COPY_DEST, false);
	barrier(out[4], UAV, D3D12_RESOURCE_STATE_COPY_SOURCE); barrier(counts, UAV, D3D12_RESOURCE_STATE_COPY_SOURCE);
	const auto d = at(rb, DXGI_FORMAT_R16G16_FLOAT, pitch), s = at(out[4]);
	cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
	cl->CopyBufferRegion(rb, uint64_t(pitch) * TH, counts, 0, 16);
	submit();

	const uint8_t *p; check(rb->Map(0, nullptr, reinterpret_cast<void **>(const_cast<uint8_t **>(&p))), "Map");
	double worst = 0; bool ok = true;
	for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x)
	{
		const uint16_t *m = reinterpret_cast<const uint16_t *>(p + (y + VY) * pitch) + (x + VX) * 2;
		const uint32_t i = (y + VY) * TW + x + VX;
		worst = std::fmax(worst, std::hypot((unhalf(m[0]) - ex[i]) * W / 2, (unhalf(m[1]) - ey[i]) * H / 2));
	}
	const uint32_t *k = reinterpret_cast<const uint32_t *>(p + uint64_t(pitch) * TH);
	printf("largest motion error: %.4f pixels\n", worst);
	if (!collect) want_total = want_written = want_moving = 0;
	printf("counts: pixels %u (expected %u), game-written %u (%u), moving %u (%u), agreeing %u (%u)\n", k[0], want_total, k[1], want_written, k[2], want_moving, k[3], want_moving);
	ok &= worst < 0.02;
	if (collect)
		ok &= k[0] == want_total && k[1] == want_written && k[2] == want_moving && k[3] == want_moving && want_moving > 100 && want_written > 10;
	else
		ok &= k[0] == 0 && k[1] == 0 && k[2] == 0 && k[3] == 0;
	if (info)
	{
		const UINT64 count = info->GetNumStoredMessages();
		for (UINT64 i = 0; i < count; ++i)
		{
			SIZE_T len = 0; info->GetMessage(i, nullptr, &len);
			std::vector<char> b(len); D3D12_MESSAGE *msg = reinterpret_cast<D3D12_MESSAGE *>(b.data());
			if (SUCCEEDED(info->GetMessage(i, msg, &len)) && msg->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) { printf("D3D12: %s\n", msg->pDescription); ok = false; }
		}
	}
	else
		printf("(no D3D12 debug layer on this PC)\n");
	printf(ok ? "PASSED\n" : "FAILED\n");
	return ok ? 0 : 1;
}
