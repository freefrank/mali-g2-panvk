/* Build the same D3D12 client against Windows or native vkd3d-proton. */
#define BENCH_D3D12
#define COBJMACROS
#define INITGUID
#include "bench.h"
#include <stdbool.h>
#ifdef _WIN32
#include <d3d12.h>
#else
#include <vkd3d_windows.h>
#include <vkd3d_d3d12.h>
#include <vulkan/vulkan.h>
#include <vkd3d_device_vkd3d_ext.h>
#endif
#include "work_dxbc.h"
#include "tile_dxbc.h"

/* A failed API call ends the standalone probe without publishing timings. */
#define CHECK(expr) do { \
   HRESULT hr_ = (expr); \
   if (FAILED(hr_)) { \
      fprintf(stderr, "%s failed (0x%08x)\n", #expr, (unsigned)hr_); \
      exit(1); \
   } \
} while (0)

struct wait_diagnostic {
   uint64_t execute_enqueue, signal_enqueue, null_wait;
   uint64_t query, target, completed;
};

static struct wait_diagnostic wait_diagnostics[256];

static ID3D12Resource *
buffer(ID3D12Device *dev, size_t bytes, D3D12_HEAP_TYPE type)
{
   D3D12_HEAP_PROPERTIES hp = {0};
   hp.Type = type;
   hp.CreationNodeMask = hp.VisibleNodeMask = 1;
   D3D12_RESOURCE_DESC desc = {0};
   desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
   desc.Width = bytes;
   desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
   desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
   if (type == D3D12_HEAP_TYPE_DEFAULT)
      desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
   ID3D12Resource *res;
   CHECK(ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &desc,
      type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ :
                                       D3D12_RESOURCE_STATE_COPY_DEST,
      NULL, &IID_ID3D12Resource, (void **)&res));
   return res;
}

static void
execute(ID3D12CommandQueue *queue, ID3D12GraphicsCommandList *list,
        ID3D12Fence *fence, UINT64 value, UINT64 wait_for,
        uint64_t *submitted, uint64_t *executed, struct wait_diagnostic *probe)
{
   ID3D12CommandList *cmd = (ID3D12CommandList *)list;
   ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &cmd);
   if (executed)
      *executed = now_ns();
   CHECK(ID3D12CommandQueue_Signal(queue, fence, value));
   *submitted = now_ns();
   /* Sample readiness once. Keep the same blocking call even if already ready. */
   if (probe && wait_for) {
      probe->target = wait_for;
      probe->completed = ID3D12Fence_GetCompletedValue(fence);
      probe->query = now_ns() - *submitted;
      if (probe->completed == UINT64_MAX) {
         fprintf(stderr, "device removed during wait diagnostic\n");
         exit(1);
      }
   }
   /* A null event waits on the calling thread on both implementations. */
   if (wait_for)
      CHECK(ID3D12Fence_SetEventOnCompletion(fence, wait_for, NULL));
}

int
run_bench(const struct config *c)
{
   const char *diagnostic = getenv("DX_BENCH_WAIT_DIAG");
   const bool readiness = diagnostic && !strcmp(diagnostic, "2");
   const bool diagnose_wait = readiness || (diagnostic && !strcmp(diagnostic, "1"));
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
   const unsigned depth = c->inflight ? c->inflight : 1;
   ID3D12CommandAllocator *allocators[MAX_INFLIGHT];
   ID3D12GraphicsCommandList *lists[MAX_INFLIGHT];
   for (unsigned i = 0; i < depth; i++) {
      CHECK(ID3D12Device_CreateCommandAllocator(dev, q.Type, &IID_ID3D12CommandAllocator,
                                               (void **)&allocators[i]));
      CHECK(ID3D12Device_CreateCommandList(dev, 0, q.Type, allocators[i], NULL,
                                          &IID_ID3D12GraphicsCommandList, (void **)&lists[i]));
      if (i)
         CHECK(ID3D12GraphicsCommandList_Close(lists[i]));
   }
   ID3D12CommandAllocator *allocator = allocators[0];
   ID3D12GraphicsCommandList *list = lists[0];
   D3D12_ROOT_PARAMETER params[2] = {0};
   params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
   params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
   params[1].Constants.Num32BitValues = 2;
   D3D12_ROOT_SIGNATURE_DESC sig = {0};
   sig.NumParameters = 2;
   sig.pParameters = params;
   ID3DBlob *blob;
   ID3D12RootSignature *root;
   CHECK(D3D12SerializeRootSignature(&sig, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL));
   CHECK(ID3D12Device_CreateRootSignature(dev, 0, ID3D10Blob_GetBufferPointer(blob),
      ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature, (void **)&root));
   ID3D10Blob_Release(blob);
   D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {0};
   pd.pRootSignature = root;
   pd.CS.pShaderBytecode = c->shared ? tile_dxbc : work_dxbc;
   pd.CS.BytecodeLength = c->shared ? sizeof(tile_dxbc) : sizeof(work_dxbc);
   ID3D12PipelineState *pso;
   CHECK(ID3D12Device_CreateComputePipelineState(dev, &pd, &IID_ID3D12PipelineState,
                                               (void **)&pso));
   UINT64 hz = 0;
   ID3D12QueryHeap *queries = NULL;
   ID3D12Resource *times = NULL;
   if (!c->inflight) {
      CHECK(ID3D12CommandQueue_GetTimestampFrequency(queue, &hz));
      if (!hz)
         return 1;
      D3D12_QUERY_HEAP_DESC qd = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
      CHECK(ID3D12Device_CreateQueryHeap(dev, &qd, &IID_ID3D12QueryHeap, (void **)&queries));
      times = buffer(dev, 16, D3D12_HEAP_TYPE_READBACK);
   }
   const unsigned width = c->groups * 64;
   const size_t bytes = sizeof(uint32_t) * width * (c->independent ? c->dispatches : 1);
   ID3D12Resource *data = buffer(dev, bytes, D3D12_HEAP_TYPE_DEFAULT);
   ID3D12Resource *upload = buffer(dev, bytes, D3D12_HEAP_TYPE_UPLOAD);
   ID3D12Resource *back = buffer(dev, bytes, D3D12_HEAP_TYPE_READBACK);
   const D3D12_GPU_VIRTUAL_ADDRESS addr = ID3D12Resource_GetGPUVirtualAddress(data);
   D3D12_RANGE empty = {0, 0};
   void *ptr;
   CHECK(ID3D12Resource_Map(upload, 0, &empty, &ptr));
   memset(ptr, 0, bytes);
   ID3D12Resource_Unmap(upload, 0, NULL);
   ID3D12GraphicsCommandList_CopyBufferRegion(list, data, 0, upload, 0, bytes);
   D3D12_RESOURCE_BARRIER trans = {0}, uav = {0};
   trans.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
   trans.Transition.pResource = data;
   trans.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
   trans.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
   ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &trans);
   uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
   uav.UAV.pResource = data;
   CHECK(ID3D12GraphicsCommandList_Close(list));
   uint64_t submitted, serial = 1;
   if (!c->record_only) {
      execute(queue, list, fence, serial, serial, &submitted, NULL, NULL);
      serial++;
   }
   for (unsigned f = 0; f < c->samples + c->warmup; f++) {
      const struct batch_window window = batch_window(c, f);
      allocator = allocators[window.slot];
      list = lists[window.slot];
      const uint64_t start = now_ns();
      CHECK(ID3D12CommandAllocator_Reset(allocator));
      CHECK(ID3D12GraphicsCommandList_Reset(list, allocator, NULL));
      if (queries)
         ID3D12GraphicsCommandList_EndQuery(list, queries, D3D12_QUERY_TYPE_TIMESTAMP, 0);
      ID3D12GraphicsCommandList_SetPipelineState(list, pso);
      ID3D12GraphicsCommandList_SetComputeRootSignature(list, root);
      ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(list, 0, addr);
      for (unsigned d = 0; d < c->dispatches; d++) {
         const uint32_t args[] = {c->independent ? d * width : 0, d};
         ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(list, 1, 2, args, 0);
         ID3D12GraphicsCommandList_Dispatch(list, c->groups, 1, 1);
         if (!c->independent || d + 1 == c->dispatches)
            ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &uav);
      }
      if (queries) {
         ID3D12GraphicsCommandList_EndQuery(list, queries, D3D12_QUERY_TYPE_TIMESTAMP, 1);
         ID3D12GraphicsCommandList_ResolveQueryData(list, queries, D3D12_QUERY_TYPE_TIMESTAMP,
                                                  0, 2, times, 0);
      }
      CHECK(ID3D12GraphicsCommandList_Close(list));
      if (c->record_only)
         continue;
      const uint64_t recorded = now_ns();
      uint64_t executed = 0;
      const bool drain = f + 1 == c->warmup || f + 1 == c->warmup + c->samples;
      const uint64_t wait_for = drain ? serial : window.wait_count ? serial - depth + 1 : 0;
      struct wait_diagnostic *diag = diagnose_wait && f >= c->warmup
         ? &wait_diagnostics[f - c->warmup] : NULL;
      execute(queue, list, fence, serial++, wait_for, &submitted,
              diagnose_wait ? &executed : NULL, readiness ? diag : NULL);
      const uint64_t done = wait_for ? now_ns() : submitted;
      uint64_t gpu = 0;
      if (queries) {
         CHECK(ID3D12Resource_Map(times, 0, NULL, &ptr));
         const uint64_t *ts = ptr;
         gpu = (uint64_t)((ts[1] - ts[0]) * 1e9 / hz);
         ID3D12Resource_Unmap(times, 0, &empty);
      }
      sample(c, f, start, recorded, submitted, done, gpu);
      if (diag) {
         diag->execute_enqueue = executed - recorded;
         diag->signal_enqueue = submitted - executed;
         diag->null_wait = done - submitted - diag->query;
      }
   }

   int rc = 0;
   if (c->record_only)
      goto release;
   CHECK(ID3D12CommandAllocator_Reset(allocator));
   CHECK(ID3D12GraphicsCommandList_Reset(list, allocator, NULL));
   trans.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
   trans.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
   ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &trans);
   ID3D12GraphicsCommandList_CopyBufferRegion(list, back, 0, data, 0, bytes);
   CHECK(ID3D12GraphicsCommandList_Close(list));
   execute(queue, list, fence, serial, serial, &submitted, NULL, NULL);
   CHECK(ID3D12Resource_Map(back, 0, NULL, &ptr));
   rc = verify(c, ptr);
   ID3D12Resource_Unmap(back, 0, &empty);
   if (diagnose_wait && !rc) {
      const unsigned iterations = 4096, warmup = 16;
      const UINT64 completed = ID3D12Fence_GetCompletedValue(fence);
      if (completed == UINT64_MAX || completed < serial) {
         fprintf(stderr, "wait diagnostic fence is not complete\n");
         rc = 1;
         goto release;
      }
      CHECK(ID3D12Device_GetDeviceRemovedReason(dev));
      for (unsigned i = 0; i < warmup; i++)
         CHECK(ID3D12Fence_SetEventOnCompletion(fence, serial, NULL));
      const uint64_t fast_start = now_ns();
      for (unsigned i = 0; i < iterations; i++)
         CHECK(ID3D12Fence_SetEventOnCompletion(fence, serial, NULL));
      const uint64_t fast_elapsed = now_ns() - fast_start;
      fprintf(stderr, "dx_wait_diag v=%d mode=%s groups=%u dispatches=%u samples=%u "
              "warmup=%u shared=%u fast_iterations=%u fast_warmup=%u",
              readiness ? 2 : 1, c->independent ? "split" : "chain", c->groups, c->dispatches,
              c->samples, c->warmup, c->shared, iterations, warmup);
      if (readiness)
         fprintf(stderr, " inflight=%u", c->inflight);
      fputc('\n', stderr);
      for (unsigned i = 0; i < c->samples; i++) {
         const struct wait_diagnostic *d = &wait_diagnostics[i];
         fprintf(stderr, "dx_wait_diag sample=%u execute_enqueue_ns=%" PRIu64
                 " signal_enqueue_ns=%" PRIu64 " null_wait_ns=%" PRIu64,
                 i, d->execute_enqueue, d->signal_enqueue, d->null_wait);
         if (readiness)
            fprintf(stderr, " query_ns=%" PRIu64 " target=%" PRIu64 " completed=%" PRIu64,
                    d->query, d->target, d->completed);
         fputc('\n', stderr);
      }
      fprintf(stderr, "dx_wait_diag fast_iterations=%u fast_elapsed_ns=%" PRIu64 "\n",
              iterations, fast_elapsed);
   }
release:
   for (unsigned i = 0; i < depth; i++) {
      ID3D12GraphicsCommandList_Release(lists[i]);
      ID3D12CommandAllocator_Release(allocators[i]);
   }
   if (queries)
      ID3D12QueryHeap_Release(queries);
   if (times)
      ID3D12Resource_Release(times);
   ID3D12Resource_Release(data);
   ID3D12Resource_Release(upload);
   ID3D12Resource_Release(back);
   ID3D12PipelineState_Release(pso);
   ID3D12RootSignature_Release(root);
   ID3D12Fence_Release(fence);
   ID3D12CommandQueue_Release(queue);
   ID3D12Device_Release(dev);
   return rc;
}
