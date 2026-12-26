/* Build the same D3D12 client against Windows or native vkd3d-proton. */
#define BENCH_D3D12 1
#define COBJMACROS
#define INITGUID
#include "draw.h"
#ifdef _WIN32
#include <d3d12.h>
#else
#include <vkd3d_windows.h>
#include <vkd3d_d3d12.h>
#include <vulkan/vulkan.h>
#include <vkd3d_device_vkd3d_ext.h>
#endif
#include "draw_vs_dxbc.h"
#include "draw_ps_dxbc.h"
#include "draw_grid_vs_dxbc.h"
#include "draw_mrt_ps_dxbc.h"

/* A failed API call ends the standalone probe without publishing timings. */
#define CHECK(expr) do { \
   HRESULT hr_ = (expr); \
   if (FAILED(hr_)) { \
      fprintf(stderr, "%s failed (0x%08x)\n", #expr, (unsigned)hr_); \
      exit(1); \
   } \
} while (0)

struct draw_slot {
   ID3D12CommandAllocator *allocator;
   ID3D12GraphicsCommandList *list;
   ID3D12Resource *target[MAX_DRAW_TARGETS], *times;
   D3D12_CPU_DESCRIPTOR_HANDLE rtv[MAX_DRAW_TARGETS];
   ID3D12QueryHeap *queries;
   unsigned frame;
};

static ID3D12Resource *
readback(ID3D12Device *dev, UINT64 bytes)
{
   D3D12_HEAP_PROPERTIES hp = {0};
   hp.Type = D3D12_HEAP_TYPE_READBACK;
   hp.CreationNodeMask = hp.VisibleNodeMask = 1;
   D3D12_RESOURCE_DESC desc = {0};
   desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
   desc.Width = bytes;
   desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
   desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
   ID3D12Resource *res;
   CHECK(ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &desc,
      D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&res));
   return res;
}

static uint64_t
execute(ID3D12CommandQueue *queue, ID3D12GraphicsCommandList *list,
        ID3D12Fence *fence, UINT64 value, UINT64 wait_for, uint64_t *executed)
{
   ID3D12CommandList *cmd = (ID3D12CommandList *)list;
   ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &cmd);
   if (executed)
      *executed = now_ns();
   CHECK(ID3D12CommandQueue_Signal(queue, fence, value));
   uint64_t submitted = now_ns();
   if (wait_for)
      CHECK(ID3D12Fence_SetEventOnCompletion(fence, wait_for, NULL));
   return submitted;
}

int
run_draw(const struct config *c)
{
   if ((c->targets != 1 && c->targets != MAX_DRAW_TARGETS) ||
       !c->inflight || c->inflight > MAX_INFLIGHT || c->grid > 1) {
      fprintf(stderr, "Invalid D3D12 draw benchmark configuration\n");
      return 1;
   }
   ID3D12Device *dev;
   CHECK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&dev));
#ifdef _WIN32
   LUID luid;
   ID3D12Device_GetAdapterLuid(dev, &luid);
   adapter(&luid, sizeof(luid));
#else
   ID3D12DeviceExt *ext;
   VkInstance instance;
   VkPhysicalDevice physical;
   VkDevice device;
   CHECK(ID3D12Device_QueryInterface(dev, &IID_ID3D12DeviceExt, (void **)&ext));
   CHECK(ID3D12DeviceExt_GetVulkanHandles(ext, &instance, &physical, &device));
   VkPhysicalDeviceIDProperties id = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
   VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                        .pNext = &id};
   vkGetPhysicalDeviceProperties2(physical, &props);
   adapter(id.deviceUUID, VK_UUID_SIZE);
   ID3D12DeviceExt_Release(ext);
#endif
   ID3D12CommandQueue *queue;
   D3D12_COMMAND_QUEUE_DESC q = {0};
   q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
   CHECK(ID3D12Device_CreateCommandQueue(dev, &q, &IID_ID3D12CommandQueue, (void **)&queue));
   ID3D12Fence *fence;
   CHECK(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence,
                                (void **)&fence));
   D3D12_ROOT_SIGNATURE_DESC sig = {0};
   ID3DBlob *blob;
   ID3D12RootSignature *root;
   CHECK(D3D12SerializeRootSignature(&sig, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL));
   CHECK(ID3D12Device_CreateRootSignature(dev, 0, ID3D10Blob_GetBufferPointer(blob),
      ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature, (void **)&root));
   ID3D10Blob_Release(blob);
   const DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
   D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
   pd.pRootSignature = root;
   pd.VS.pShaderBytecode = c->grid ? draw_grid_vs_dxbc : draw_vs_dxbc;
   pd.VS.BytecodeLength = c->grid ? sizeof(draw_grid_vs_dxbc) : sizeof(draw_vs_dxbc);
   pd.PS.pShaderBytecode = c->targets == MAX_DRAW_TARGETS ? draw_mrt_ps_dxbc : draw_ps_dxbc;
   pd.PS.BytecodeLength = c->targets == MAX_DRAW_TARGETS ? sizeof(draw_mrt_ps_dxbc) : sizeof(draw_ps_dxbc);
   pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
   pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
   pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
   pd.RasterizerState.DepthClipEnable = TRUE;
   pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
   pd.SampleMask = UINT32_MAX;
   pd.SampleDesc.Count = 1;
   pd.NumRenderTargets = c->targets;
   for (unsigned t = 0; t < c->targets; t++)
      pd.RTVFormats[t] = format;
   /* IndependentBlendEnable is false, so all attachments use RT0's state. */
   D3D12_RENDER_TARGET_BLEND_DESC *rt = &pd.BlendState.RenderTarget[0];
   rt->BlendEnable = c->blend != 0;
   rt->SrcBlend = rt->SrcBlendAlpha = D3D12_BLEND_ONE;
   rt->DestBlend = rt->DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
   rt->BlendOp = rt->BlendOpAlpha = D3D12_BLEND_OP_ADD;
   rt->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
   ID3D12PipelineState *pso;
   CHECK(ID3D12Device_CreateGraphicsPipelineState(dev, &pd, &IID_ID3D12PipelineState,
                                                 (void **)&pso));

   D3D12_HEAP_PROPERTIES hp = {0};
   hp.Type = D3D12_HEAP_TYPE_DEFAULT;
   hp.CreationNodeMask = hp.VisibleNodeMask = 1;
   D3D12_RESOURCE_DESC desc = {0};
   desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
   desc.Width = c->width;
   desc.Height = c->height;
   desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
   desc.Format = format;
   desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
   D3D12_CLEAR_VALUE clear = {0};
   clear.Format = format;
   D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
   hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
   hd.NumDescriptors = c->inflight * c->targets;
   ID3D12DescriptorHeap *heap;
   CHECK(ID3D12Device_CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&heap));
   D3D12_CPU_DESCRIPTOR_HANDLE rtv;
   heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(heap, &rtv);
   const UINT stride = ID3D12Device_GetDescriptorHandleIncrementSize(dev, hd.Type);

   UINT64 hz = 0;
   if (c->timestamps) {
      CHECK(ID3D12CommandQueue_GetTimestampFrequency(queue, &hz));
      if (!hz) {
         fprintf(stderr, "zero timestamp frequency\n");
         return 1;
      }
   }
   struct draw_slot slots[MAX_INFLIGHT] = {0};
   for (unsigned i = 0; i < c->inflight; i++) {
      struct draw_slot *s = &slots[i];
      CHECK(ID3D12Device_CreateCommandAllocator(dev, q.Type, &IID_ID3D12CommandAllocator,
                                               (void **)&s->allocator));
      CHECK(ID3D12Device_CreateCommandList(dev, 0, q.Type, s->allocator, NULL,
                                          &IID_ID3D12GraphicsCommandList, (void **)&s->list));
      CHECK(ID3D12GraphicsCommandList_Close(s->list));
      for (unsigned t = 0; t < c->targets; t++) {
         CHECK(ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_RENDER_TARGET, &clear, &IID_ID3D12Resource, (void **)&s->target[t]));
         s->rtv[t].ptr = rtv.ptr + (i * c->targets + t) * stride;
         ID3D12Device_CreateRenderTargetView(dev, s->target[t], NULL, s->rtv[t]);
      }
      if (c->timestamps) {
         D3D12_QUERY_HEAP_DESC qd = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
         CHECK(ID3D12Device_CreateQueryHeap(dev, &qd, &IID_ID3D12QueryHeap, (void **)&s->queries));
         s->times = readback(dev, 2 * sizeof(UINT64));
      }
   }
   const char *diag = getenv("DX_BENCH_WAIT_DIAG");
   const int split_submit = diag && !strcmp(diag, "1");
   uint64_t execute_ns[256];
   D3D12_VIEWPORT vp = {0, 0, (float)c->width, (float)c->height, 0, 1};
   D3D12_RECT rect = {0, 0, (LONG)c->width, (LONG)c->height};
   D3D12_RANGE empty = {0, 0};
   void *ptr;
   UINT64 serial = 1;
   for (unsigned f = 0; f < c->warmup + c->samples; f++) {
      const struct batch_window window = batch_window(c, f);
      struct draw_slot *s = &slots[window.slot];
      s->frame = f;
      ID3D12GraphicsCommandList *list = s->list;
      ID3D12QueryHeap *queries = s->queries;
      /* The final batch of each phase drains every slot on one queue fence. */
      const UINT64 wait_for = !window.wait_count ? 0 : window.wait_count == c->inflight
         ? serial : slots[window.wait_first].frame + 1;
      const uint64_t start = now_ns();
      CHECK(ID3D12CommandAllocator_Reset(s->allocator));
      CHECK(ID3D12GraphicsCommandList_Reset(list, s->allocator, pso));
      ID3D12GraphicsCommandList_SetGraphicsRootSignature(list, root);
      ID3D12GraphicsCommandList_IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      ID3D12GraphicsCommandList_RSSetViewports(list, 1, &vp);
      ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &rect);
      ID3D12GraphicsCommandList_OMSetRenderTargets(list, c->targets, s->rtv, FALSE, NULL);
      if (queries)
         ID3D12GraphicsCommandList_EndQuery(list, queries, D3D12_QUERY_TYPE_TIMESTAMP, 0);
      for (unsigned t = 0; t < c->targets; t++)
         ID3D12GraphicsCommandList_ClearRenderTargetView(list, s->rtv[t], clear.Color, 0, NULL);
      for (unsigned d = 0; d < c->draws; d++)
         ID3D12GraphicsCommandList_DrawInstanced(list, draw_vertices(c), 1, 0, 0);
      if (queries) {
         ID3D12GraphicsCommandList_EndQuery(list, queries, D3D12_QUERY_TYPE_TIMESTAMP, 1);
         ID3D12GraphicsCommandList_ResolveQueryData(list, queries, D3D12_QUERY_TYPE_TIMESTAMP,
                                                   0, 2, s->times, 0);
      }
      CHECK(ID3D12GraphicsCommandList_Close(list));
      const uint64_t recorded = now_ns();
      uint64_t executed = 0;
      const uint64_t submitted = execute(queue, list, fence, serial++, wait_for,
                                         split_submit ? &executed : NULL);
      const uint64_t done = wait_for ? now_ns() : submitted;
      if (split_submit && f >= c->warmup)
         execute_ns[f - c->warmup] = executed - recorded;
      sample(c, f, start, recorded, submitted, done, 0);
      /* CPU wait belongs to this submission, GPU time to the slot just retired. */
      for (unsigned j = 0; queries && j < window.wait_count; j++) {
         const struct draw_slot *retired = &slots[window.wait_first + j];
         CHECK(ID3D12Resource_Map(retired->times, 0, NULL, &ptr));
         const UINT64 *ts = ptr;
         if (retired->frame >= c->warmup)
            timings[retired->frame - c->warmup].gpu = (uint64_t)((ts[1] - ts[0]) * 1e9 / hz);
         ID3D12Resource_Unmap(retired->times, 0, &empty);
      }
   }

   /* Reuse one staging buffer after the timed batches have drained. */
   D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
   UINT64 bytes;
   dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
   ID3D12Device_GetCopyableFootprints(dev, &desc, 0, 1, 0, &dst.PlacedFootprint,
                                     NULL, NULL, &bytes);
   src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
   D3D12_RESOURCE_BARRIER trans = {0};
   trans.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
   trans.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
   trans.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
   ID3D12GraphicsCommandList *list = slots[0].list;
   dst.pResource = readback(dev, bytes);
   int rc = 0;
   for (unsigned i = 0; i < c->inflight; i++) {
      for (unsigned t = 0; t < c->targets; t++) {
         CHECK(ID3D12CommandAllocator_Reset(slots[0].allocator));
         CHECK(ID3D12GraphicsCommandList_Reset(list, slots[0].allocator, NULL));
         trans.Transition.pResource = src.pResource = slots[i].target[t];
         ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &trans);
         ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
         CHECK(ID3D12GraphicsCommandList_Close(list));
         execute(queue, list, fence, serial, serial, NULL);
         ++serial;
         CHECK(ID3D12Device_GetDeviceRemovedReason(dev));
         CHECK(ID3D12Resource_Map(dst.pResource, 0, NULL, &ptr));
         rc |= verify_draw(c, ptr, dst.PlacedFootprint.Footprint.RowPitch, i, t);
         ID3D12Resource_Unmap(dst.pResource, 0, &empty);
      }
   }
   ID3D12Resource_Release(dst.pResource);
   if (!rc && split_submit) {
      for (unsigned i = 0; i < c->samples; ++i)
         fprintf(stderr, "draw_wait sample=%u execute_ns=%" PRIu64 " signal_ns=%" PRIu64
                 " wait_ns=%" PRIu64 "\n", i, execute_ns[i], timings[i].submit - execute_ns[i],
                 timings[i].wait);
   }
   for (unsigned i = 0; i < c->inflight; i++) {
      struct draw_slot *s = &slots[i];
      ID3D12GraphicsCommandList_Release(s->list);
      ID3D12CommandAllocator_Release(s->allocator);
      if (s->times) ID3D12Resource_Release(s->times);
      if (s->queries) ID3D12QueryHeap_Release(s->queries);
      for (unsigned t = 0; t < c->targets; t++)
         ID3D12Resource_Release(s->target[t]);
   }
   ID3D12DescriptorHeap_Release(heap);
   ID3D12PipelineState_Release(pso);
   ID3D12RootSignature_Release(root);
   ID3D12Fence_Release(fence);
   ID3D12CommandQueue_Release(queue);
   ID3D12Device_Release(dev);
   return rc;
}
