"""Device-loss paths: the production function bodies, cut out of the sources, against stubs that fail on purpose.
usage: faults.py OUT DXVK_SRC DRIVER_CPP TU_KNL_WIN32_CC"""
from pathlib import Path
import subprocess, sys

out, dxvk, drv, knl = map(Path, sys.argv[1:])
cs, queue = ((dxvk/'dxvk'/f).read_text() for f in ('dxvk_cs.cpp', 'dxvk_queue.cpp'))
imm, ctx = ((dxvk/'d3d11'/f).read_text() for f in ('d3d11_context_imm.cpp', 'd3d11_context.h'))
drv, knl = drv.read_text(), knl.read_text()

def cut(s, a, b):
    i = s.index(a)
    return s[i:s.index(b, i)]

LOST = '''
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <utility>
#define CHECK(x) do { if (!(x)) { printf("  line: %s\\n", #x); return 1; } } while (0)
#define unlikely(x) (x)
#define likely(x) (x)
enum VkResult { VK_SUCCESS = 0, VK_ERROR_DEVICE_LOST = -4 };
struct DxvkError { DxvkError(const char*) {} };
'''
tests = {}

# A command throws in the middle of a chunk.
tests['chunk'] = LOST + '''
struct Device { VkResult st = VK_SUCCESS; VkResult getDeviceStatus() { return st; } void notifyDeviceLost() { st = VK_ERROR_DEVICE_LOST; } } device;
struct DxvkContext { void addStatCtr(int, int) {} } context;
namespace DxvkStatCounter { int CsChunkCount; }
namespace DxvkCsChunkFlag { int SingleUse; }
int executed[3], destroyed[3];
struct DxvkCsCmd { int id; DxvkCsCmd *n; DxvkCsCmd *next() { return n; }
  void exec(DxvkContext*) { ++executed[id]; if (id == 1) throw DxvkError(""); } ~DxvkCsCmd() { ++destroyed[id]; } };
struct DxvkCsChunk { size_t m_commandOffset = 42; DxvkCsCmd *m_head = nullptr, **m_next = &m_head; struct { bool test(int) { return true; } } m_flags;
  bool empty() { return !m_commandOffset; } void executeAll(DxvkContext*); void reset(); };
struct DxvkCsChunkRef { DxvkCsChunk *p = nullptr; DxvkCsChunkRef() {} DxvkCsChunkRef(DxvkCsChunk *c) : p(c) {}
  DxvkCsChunkRef(DxvkCsChunkRef &&o) : p(std::exchange(o.p, nullptr)) {} DxvkCsChunkRef &operator=(DxvkCsChunkRef &&o) { drop(); p = std::exchange(o.p, nullptr); return *this; }
  ~DxvkCsChunkRef() { drop(); } void drop() { if (p) p->reset(); p = nullptr; } DxvkCsChunk *operator->() { return p; } };
template<class T> struct Ptr { T *p; T *ptr() { return p; } T *operator->() { return p; } };
struct DxvkCsThread { static constexpr uint64_t SynchronizeAll = ~0ull; Ptr<Device> m_device{&device}; Ptr<DxvkContext> m_context{&context};
  std::atomic<uint64_t> m_seqOrdered{0}; std::recursive_mutex m_mutex;
  uint64_t dispatchChunk(DxvkCsChunkRef&&); void synchronize(uint64_t); void execute(DxvkCsChunkRef&&); };
''' + cut(cs, 'void DxvkCsChunk::executeAll', 'DxvkCsChunkPool::DxvkCsChunkPool') + cut(cs, 'uint64_t DxvkCsThread::dispatchChunk', 'void DxvkCsThread::injectChunk') \
    + cut(cs, 'void DxvkCsThread::synchronize', '\n}') + '''
int main() {
  alignas(DxvkCsCmd) char buf[3 * sizeof(DxvkCsCmd)];
  DxvkCsChunk chunk; DxvkCsThread thread;
  for (int i = 2; i >= 0; i--) { chunk.m_head = new (buf + i * sizeof(DxvkCsCmd)) DxvkCsCmd{i, chunk.m_head}; }
  int thrown = 0;
  { DxvkCsChunkRef mine(&chunk);
    try { thread.dispatchChunk(std::move(mine)); } catch (const DxvkError&) { thrown++; }
    CHECK(thrown == 1); CHECK(mine.p); CHECK(!mine->empty());
    try { thread.dispatchChunk(std::move(mine)); } catch (const DxvkError&) { thrown++; }
    try { thread.synchronize(0); } catch (const DxvkError&) { thrown++; }
    CHECK(thrown == 3); CHECK(mine.p); CHECK(device.st == VK_ERROR_DEVICE_LOST); }
  for (int i = 0; i < 3; i++) CHECK(destroyed[i] == 1);
  CHECK(executed[0] == 1 && executed[1] == 1 && executed[2] == 0);
  return 0;
}'''

# The dispatch throws while a draw with data opens a new chunk; a flush on a lost device must not wait for a submission.
tests['context'] = LOST + '''
enum class D3D11CmdType { None, Draw };
struct Block {} block;
struct Chunk { template<class M, class C> Block *pushCmd(C&, size_t) { return nullptr; } };
struct Ref { Chunk c; Chunk *operator->() { return &c; } };
enum class GpuFlushType { ImplicitWeakHint };
constexpr bool IsDeferred = false;
struct Ctx {
  D3D11CmdType m_csDataType = D3D11CmdType::None; Block *m_csData = nullptr; Ref m_csChunk;
  Ctx *GetTypedContext() { return this; } void EmitCsChunk(Ref&&) { throw DxvkError(""); } Ref AllocCsChunk() { return {}; } void ConsiderFlush(GpuFlushType) {}
''' + cut(ctx, 'template<typename M, bool AllowFlush = true, typename Cmd>\n    void EmitCsCmd', 'void FlushCsChunk()') + '''};
using HANDLE = void*; using BOOL = int; struct DxvkCsThread { static constexpr uint64_t SynchronizeAll = ~0ull; };
bool waited;
struct Dev { void waitForSubmission(uint64_t) { waited = true; } } dev;
struct D3D11ImmediateContext { Dev *m_device = &dev; uint64_t m_submissionId = 1; bool m_hasPendingUnresolvedPass;
  uint64_t GetPendingCsChunks() { return 0; } void SynchronizeCsThread(uint64_t) { throw DxvkError(""); } void ExecuteFlush(GpuFlushType, HANDLE, BOOL); };
''' + cut(imm, 'void D3D11ImmediateContext::ExecuteFlush', 'm_hasPendingUnresolvedPass = false') + '''}
int main() {
  Ctx c; int cmd = 0;
  try { c.EmitCsCmd<int>(D3D11CmdType::Draw, 1, std::move(cmd)); return 2; } catch (const DxvkError&) {}
  CHECK(c.m_csDataType == D3D11CmdType::None || c.m_csData);
  D3D11ImmediateContext i;
  try { i.ExecuteFlush(GpuFlushType::ImplicitWeakHint, nullptr, true); } catch (const DxvkError&) {}
  CHECK(!waited);
  return 0;
}'''

# Loss at submit: fences still get signalled. Loss while a list is in flight: its memory is not recorded into again.
tests['queue'] = LOST + '''
#include <queue>
namespace dxvk { using mutex = std::mutex; }
namespace str { template<class... A> std::string format(A...) { return {}; } }
struct Logger { static void err(std::string) {} };
int resets, recycles;
struct List { void reset() { ++resets; } } list;
struct DxvkSubmitEntry { struct { List *cmdList; } submit; struct { void *presenter; } present; };
struct Dev { void recycleCommandList(List*) { ++recycles; } } dev, *m_device = &dev;
std::atomic<VkResult> m_lastError{VK_SUCCESS};
std::queue<DxvkSubmitEntry> m_submitQueue, m_finishQueue; std::mutex m_mutex; struct { void notify_all() {} } m_submitCond;
bool submitted(VkResult status) { DxvkSubmitEntry entry{{&list}, {nullptr}}; m_submitQueue.push(entry); bool drain = false;
''' + cut(queue, '// On success, pass it on to the queue thread', 'if (drain)') + '''return drain; }
int idles; struct Idle { void waitForIdle() { ++idles; } };
void failed(VkResult status) { Idle idle, *m_device = &idle; (void) m_device;
''' + cut(queue, 'if (status != VK_SUCCESS)', '} else if (entry.present.presenter') + '''}
void finished() { DxvkSubmitEntry entry{{&list}, {nullptr}};
''' + cut(queue, '// Free the command list and associated objects now', '\n    }\n') + '''}
int main() {
  finished(); CHECK(resets == 1 && recycles == 1);
  submitted(VK_SUCCESS); CHECK(m_finishQueue.size() == 1);
  CHECK(!submitted(VK_ERROR_DEVICE_LOST)); CHECK(m_lastError == VK_ERROR_DEVICE_LOST); CHECK(m_submitQueue.empty());
  CHECK(m_finishQueue.size() == 2);
  finished(); CHECK(resets == 1 && recycles == 1);
  m_lastError = VK_SUCCESS; failed(VkResult(-1)); CHECK(!idles); /* out of memory: the wait would be for itself */
  CHECK(m_lastError == VK_ERROR_DEVICE_LOST); finished(); CHECK(resets == 1);
  return 0;
}'''

# A Destroy call reaches submit() on a device whose loss nobody has noticed yet.
tests['submit'] = LOST + '''
using HRESULT = int; constexpr HRESULT S_OK = 0, D3DDDIERR_DEVICEREMOVED = -5;
#define FAILED(x) ((x) < 0)
struct Dev { struct { int (*lost)(void*); void *state; } rt; struct { struct D { HRESULT r; HRESULT GetDeviceRemovedReason() { return r; } } *pDev; int *pCtx; } core; };
bool boom; void backendSubmit(int*) { if (boom) throw DxvkError(""); } void logLine(const char*) {}
''' + cut(drv, 'static bool lost(Dev *d)', 'static void deallocate') + '''
int main() {
  decltype(Dev::core)::D dx{0}; Dev d{{[](void*) { return 0; }, &d}, {&dx, nullptr}};
  CHECK(submit(&d) == S_OK);
  dx.r = -1; CHECK(submit(&d) == D3DDDIERR_DEVICEREMOVED);
  dx.r = 0; boom = true;
  try { CHECK(submit(&d) == D3DDDIERR_DEVICEREMOVED); } catch (const DxvkError&) { CHECK(!"exception left submit"); }
  return 0;
}'''

# The kernel takes the job and refuses the signal.
tests['signal'] = LOST + '''
#include <cstring>
using UINT = unsigned; enum tu_io_result { TU_IO_OK, TU_IO_ERROR, TU_IO_REMOVED, TU_IO_TIMEOUT, TU_IO_NO_RESOURCE }; enum { GW_MAGIC, GG_MAX_IBS = 3 };
uint32_t early_resets;
#define p_atomic_xchg(p, v) std::exchange(*(p), v)
#define p_atomic_add(p, v) (*(p) += (v))
#define MIN2(a, b) ((a) < (b) ? (a) : (b))
struct gw_submit { uint32_t magic, count; }; struct gw_progress { uint64_t value, early; };
struct gg_ib { uint64_t iova; uint32_t dwords, reserved; };
struct gg_submit_in { uint32_t count, pad; }; struct gg_submit_out { uint64_t fence; };
struct wddm_bo { wddm_bo *next; uint64_t fence; bool imported; unsigned handle; uint64_t va; void *host; };
struct wddm { void *rt; int device; bool cb, dead, removed, probe; int lock, sync, fence_event, paging_sync, adapter; uint64_t submitted, *done, *paging_done, completed, early, counted;
  wddm_bo *deferred, *imports, *marker; };
void AcquireSRWLockExclusive(int *p) { if ((*p)++) __builtin_trap(); } void ReleaseSRWLockExclusive(int *p) { --*p; }
void AcquireSRWLockShared(int*) {} void ReleaseSRWLockShared(int*) {}
bool rt_inside(...) { return true; }
int frees, waits; tu_io_result signal_result = TU_IO_OK;
uint64_t *lose_on_wait;
void wddm_destroy(...) { ++frees; } void k_unmap_va(...) {} tu_io_result k_wait(...) { return TU_IO_OK; }
struct Packet { gw_submit h; uint64_t value, early; gg_ib ibs[GG_MAX_IBS]; } packet;
tu_io_result k_submit(wddm*, gg_ib*, void *p, UINT len) { memcpy(&packet,p,len); return TU_IO_OK; }
tu_io_result k_signal(...) { return signal_result; }
using HANDLE = int; using DWORD = unsigned; using D3DKMT_HANDLE = int;
enum { FALSE, INFINITE = ~0u };
#define DIV_ROUND_UP(x,y) (((x)+(y)-1)/(y))
int CreateEventW(...) { return 1; } void CloseHandle(...) {} void MemoryBarrier() {}
uint64_t GetTickCount64() { return waits; }
void Sleep(int) { ++waits; }
enum { KMTQAITYPE_ADAPTERTYPE = 15 }; struct D3DKMT_ADAPTERTYPE { unsigned Value; }; int asked, gone_at;
struct D3DKMT_QUERYADAPTERINFO { int hAdapter, Type; void *pPrivateDriverData; UINT PrivateDriverDataSize; };
int D3DKMTQueryAdapterInfo(D3DKMT_QUERYADAPTERINFO *q) { /* dxgkrnl refuses a stopped adapter before it looks at the type */
  ++asked; if (q->hAdapter != 5 || waits > 100000) __builtin_trap();
  return gone_at && waits >= gone_at ? 0xc00002b6 : asked % 2 ? 0 : 0xc000000d; }
enum { D3DKMT_DEVICESTATE_EXECUTION = 1, D3DKMT_DEVICEEXECUTION_ACTIVE = 1 }; int stopped_at;
struct D3DKMT_GETDEVICESTATE { int hDevice, StateType, ExecutionState; };
int D3DKMTGetDeviceState(D3DKMT_GETDEVICESTATE *s) { if (waits > 100000) __builtin_trap(); s->ExecutionState = stopped_at && waits >= stopped_at ? 2 : 1; return 0; }
int WaitForSingleObject(int, DWORD ms) { ++waits; if (ms > 10) __builtin_trap(); if (lose_on_wait) *lose_on_wait = UINT64_MAX; return 0; }
wddm_bo **wddm_find_import(...) { return nullptr; }
''' + cut(knl, 'static uint64_t\nwddm_completed', '#define WDDM_VA_ALIGN') \
    + cut(knl, 'static void\nwddm_reap', 'static tu_io_result\nk_create') + cut(knl, 'static tu_io_result\nwddm_submit', 'static tu_io_result\nwddm_status') \
    + cut(knl, 'static void\numd_detach', 'static void\numd_shutdown') + '''
int main() {
  uint64_t done = 6; wddm w{}; w.cb = true; w.submitted = 6; w.done = &done;
  uint32_t page[1024] = {6}; wddm_bo marker{}; marker.host = page; marker.va = 0x20000; w.marker = &marker; w.completed = 6;
  struct { gg_submit_in i; gg_ib b[3]; } in{{2}, {}}; gg_submit_out out{};
  CHECK(wddm_submit(&w, &in.i, &out) == TU_IO_OK && out.fence == 7);
  done = 7;
  uint64_t observed = 0;
  CHECK(wddm_wait(&w, false, 7, 0, &observed) == TU_IO_TIMEOUT && observed == 6);
  CHECK(wddm_wait(&w, false, 7, 2000000) == TU_IO_TIMEOUT && waits == 2);
  CHECK(packet.h.count == 3 && packet.value == 7 && packet.ibs[2].iova == 0x20040 && packet.ibs[2].dwords == 8);
  CHECK(page[18] == 0x70268000 && page[19] == 0x70460004 && page[20] == 0x08000031 && page[21] == marker.va && page[23] == 7);
  wddm_bo live{nullptr,7}; w.deferred = &live;
  wddm_reap(&w); CHECK(!frees && w.early == 1);
  CHECK(wddm_submit(&w, &in.i, &out) != TU_IO_OK && page[23] == 7);
  uint64_t paging = 99; w.paging_done = &paging;
  CHECK(wddm_wait(&w, true, 99, 0) == TU_IO_OK);
  done = UINT64_MAX; w.marker = nullptr;
  CHECK(wddm_wait(&w, false, 7, UINT64_MAX) == TU_IO_REMOVED);
  CHECK(wddm_wait(&w, true, 99, UINT64_MAX) == TU_IO_REMOVED);
  w.marker = &marker;
  page[0] = 7; done = 6; CHECK(wddm_wait(&w, false, 7, 0) == TU_IO_TIMEOUT);
  done = 7; CHECK(wddm_wait(&w, false, 7, 0) == TU_IO_OK);
  wddm_reap(&w); CHECK(frees == 1); frees = waits = 0;
  in.i.count = 3; CHECK(wddm_submit(&w, &in.i, &out) != TU_IO_OK); in.i.count = 2;
  done = w.completed = w.submitted = page[0] = 0xffffffffu;
  early_resets = 3;
  CHECK(wddm_submit(&w, &in.i, &out) == TU_IO_OK && out.fence == 0x100000001ull && packet.early == 1);
  CHECK(packet.h.count == 0x30003 && packet.value == out.fence);
  CHECK(wddm_wait(&w, false, out.fence, 0) == TU_IO_TIMEOUT);
  done = out.fence; page[0] = 1;
  out.fence = 0; signal_result = TU_IO_ERROR;
  CHECK(wddm_submit(&w, &in.i, &out) != TU_IO_OK && !out.fence);
  wddm_bo b{nullptr, w.submitted}; w.deferred = &b; /* as GG_IOC_FREE does */
  wddm_reap(&w); CHECK(!frees); CHECK(w.removed);
  umd_detach(&w, 1); CHECK(!waits); /* would never end */
  done = UINT64_MAX; wddm_reap(&w); CHECK(!frees);
  w.dead = true; wddm_reap(&w); CHECK(frees == 1);
  w = {}; w.probe = true; done = 0; w.done = &done; signal_result = TU_IO_OK;
  CHECK(wddm_submit(&w, &in.i, &out) == TU_IO_OK && packet.h.count == 2);
  done = 1; CHECK(wddm_wait(&w, false, 1, 0) == TU_IO_OK);
  lose_on_wait = &done; w.paging_done = &paging;
  CHECK(wddm_wait(&w, true, 100, UINT64_MAX) == TU_IO_REMOVED);
  /* Stopped adapter: Windows neither signals the fence nor writes UINT64_MAX (OBSERVED, DWM waited for ever). */
  lose_on_wait = nullptr;
  for (int how = 0; how < 3; how++) { /* job, paging, signalled fence whose marker never comes */
    w = {}; w.cb = true; w.adapter = 5; w.done = &done; w.paging_done = &paging; w.submitted = 7; w.completed = 6; w.marker = &marker;
    page[0] = 6; done = how == 2 ? 7 : 6; paging = 1; waits = asked = 0; gone_at = 1000;
    CHECK(wddm_wait(&w, how == 1, 7, UINT64_MAX) == TU_IO_REMOVED);
    CHECK(w.removed && waits >= 1000 && waits <= 1300 && asked > 1 && asked < 20);
  }
  /* Vulkan after a GPU reset: the adapter works again, only this device is stopped. */
  w = {}; w.adapter = 5; w.done = &done; w.submitted = 7; w.completed = 6; w.marker = &marker; page[0] = done = 6;
  waits = gone_at = 0; stopped_at = 1000;
  CHECK(wddm_wait(&w, false, 7, UINT64_MAX) == TU_IO_REMOVED && w.removed && waits >= 1000 && waits <= 1300);
  w.removed = false; waits = asked = 0; done = 6;
  CHECK(wddm_wait(&w, false, 7, 50000000) == TU_IO_TIMEOUT && !asked); /* short waits ask nothing */
  return 0;
}'''

tests['split'] = LOST + '''
#include <cstring>
#define MIN2(a,b) ((a)<(b)?(a):(b))
enum { GG_MAX_IBS = 3, GG_IOC_SUBMIT, TU_IO_OK = 0 };
struct gg_ib { unsigned id; };
struct gg_submit_in { unsigned count; };
struct gg_submit_out { uint64_t fence; };
struct P { uint64_t win32_last_fence; } p;
struct tu_device { P *physical_device; int vk; };
int n, sent;
VkResult wait_fence(tu_device*, uint64_t value, uint64_t) { return value == n ? VK_SUCCESS : VK_ERROR_DEVICE_LOST; }
VkResult vk_device_set_lost(...) { return VK_ERROR_DEVICE_LOST; }
int io(P*, int, gg_submit_in &h, gg_submit_out &o, unsigned bytes) {
  if (!h.count || h.count >= GG_MAX_IBS || bytes != sizeof(h)+sizeof(gg_ib)*h.count) return -1;
  for (unsigned i = 0; i < h.count; i++) if (((gg_ib*)(&h+1))[i].id != ++sent) return -1;
  o.fence = ++n; return 0;
}
''' + cut(knl, 'static VkResult\nsubmit_ibs', 'void\ntu_knl_win32_written') + '''
int main() {
  gg_ib ibs[] = {{1},{2},{3}}; tu_device dev{&p};
  CHECK(submit_ibs(&dev, ibs, 3) == VK_SUCCESS && n == 2 && sent == 3 && p.win32_last_fence == 2);
}'''

if 'read_force_sysmem' in knl:
    tests['sysmem'] = LOST + '''
#include <cwchar>
using DWORD = unsigned; enum { HKEY_LOCAL_MACHINE, RRF_RT_REG_DWORD, ERROR_SUCCESS = 0, TU_DEBUG_SYSMEM = 8 };
struct { std::atomic<uint64_t> debug{1}; uint64_t start_debug = 1; } tu_env;
#define mesa_logi(x)
int status; DWORD value;
int RegGetValueW(int, const wchar_t *key, const wchar_t *name, int, void*, DWORD *data, DWORD *size) {
  if (wcscmp(key, L"SOFTWARE\\\\GarnetWddm") || wcscmp(name, L"ForceSysmem") || *size != 4) return 87;
  *data = value; return status; }
''' + cut(knl, 'static void\nread_force_sysmem', 'static bool\nopen_marker') + '''
int main() {
  status = 2; value = 1; read_force_sysmem(); CHECK(tu_env.debug == 1);  /* absent */
  status = 5; read_force_sysmem(); CHECK(tu_env.debug == 1);             /* access denied */
  status = 0; value = 0; read_force_sysmem(); CHECK(tu_env.debug == 1);
  value = 1; read_force_sysmem(); CHECK(tu_env.debug == 9 && tu_env.start_debug == 9);
  return 0;
}'''
else:
    tests['sysmem'] = '#include <cstdio>\nint main() { puts("  no registry switch"); return 1; }'

# A buffer whose memory cannot be allocated: an error, not a null pointer, and nothing left in the allocator's map.
buf, bufh = ((dxvk/'dxvk'/f).read_text() for f in ('dxvk_buffer.cpp', 'dxvk_buffer.h'))
tests['alloc'] = LOST + '''
#include <memory>
#include <set>
template<class T> using Rc = std::shared_ptr<T>;
using VkMemoryPropertyFlags = int; using VkBufferUsageFlags = int;
enum { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT = 1 };
enum class DxvkDebugFlag { Capture };
struct VkBufferCreateInfo { int t, flags, usage, size; };
struct DxvkBufferCreateInfo { int flags, usage, size, stages; const char *debugName; };
struct DxvkSharingModeInfo { void fill(VkBufferCreateInfo&) const {} };
struct DxvkResourceAllocation {}; struct DxvkLocalAllocationCache;
struct DxvkAllocationInfo { uint64_t resourceCookie; int properties; };
namespace util { int shaderStages(int) { return 0; } }
struct Flags { bool test(DxvkDebugFlag) { return false; } };
struct DxvkDevice { int vkd() { return 0; } DxvkSharingModeInfo getSharingMode() { return {}; } Flags debugFlags() { return {}; } };
bool fail; std::set<void*> known;
struct DxvkMemoryAllocator {
  void registerResource(void *r) { known.insert(r); } void unregisterResource(void *r) { known.erase(r); }
  Rc<DxvkResourceAllocation> createBufferResource(VkBufferCreateInfo&, DxvkAllocationInfo&, void*) { return fail ? nullptr : std::make_shared<DxvkResourceAllocation>(); } };
struct DxvkPagedResource { DxvkMemoryAllocator *m_allocator; DxvkPagedResource(DxvkMemoryAllocator &a) : m_allocator(&a) {} uint64_t cookie() { return 1; } };
struct DxvkBuffer : DxvkPagedResource { int m_vkd, m_properties, m_shaderStages; DxvkSharingModeInfo m_sharingMode; DxvkBufferCreateInfo m_info; std::string m_debugName;
  Rc<DxvkResourceAllocation> m_storage; std::string createDebugName(const char*) { return ""; }
  DxvkBuffer(DxvkDevice*, const DxvkBufferCreateInfo&, DxvkMemoryAllocator&, VkMemoryPropertyFlags); ~DxvkBuffer();
  Rc<DxvkResourceAllocation> assignStorage(Rc<DxvkResourceAllocation>&& s) { if (!s) { puts("  null storage used"); _Exit(1); } m_storage = std::move(s); return nullptr; }
  Rc<DxvkResourceAllocation> allocateStorage() { return allocateStorage(nullptr); }
''' + cut(bufh, '    Rc<DxvkResourceAllocation> allocateStorage(DxvkLocalAllocationCache* cache)', '    /**') + '};' \
    + cut(buf, '  DxvkBuffer::DxvkBuffer(', '\n\n\n  DxvkBuffer::DxvkBuffer(') + cut(buf, '  DxvkBuffer::~DxvkBuffer', '\n\n\n') + '''
int main() {
  DxvkDevice dev; DxvkMemoryAllocator mem; int thrown = 0;
  { DxvkBuffer ok(&dev, {}, mem, 0); CHECK(known.size() == 1); }
  CHECK(known.empty());
  fail = true;
  try { DxvkBuffer bad(&dev, {}, mem, 0); } catch (const DxvkError&) { thrown++; }
  CHECK(thrown == 1); CHECK(known.empty());
  return 0;
}'''

# Mesa submits even after it failed to replace a timeline semaphore by its point (lost device): the sync is not ours then.
tests['lost_sync'] = LOST + '''
#include <cstddef>
constexpr VkResult VK_ERROR_OUT_OF_HOST_MEMORY = (VkResult) -1;
#define container_of(p, t, m) ((t *) ((char *) (p) - offsetof(t, m)))
#define p_atomic_read(p) (*(p))
#define p_atomic_set(p, v) (*(p) = (v))
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#define util_dynarray_num_elements(a, t) 1
static constexpr uint64_t unsignaled = 1ull << 32;
struct { int count; } written_primaries;
struct vk_sync { const void *type; int flags; };
struct vk_sync_wait { vk_sync *sync; }; struct vk_sync_signal { vk_sync *sync; }; struct tu_u_trace_submission_data; struct gg_ib;
struct win32_submit { struct { int size; void *data; } ibs; bool failed; };
struct Vk { bool lost; };
struct Pdev { int win32_submit_mutex; uint64_t win32_last_fence; };
struct tu_device { Vk vk; Pdev *physical_device; };
struct tu_queue { tu_device *device; uint64_t win32_fence; uint32_t fence; };
void mtx_lock(int *) {} void mtx_unlock(int *) {}
bool vk_device_is_lost(Vk *d) { return d->lost; }
VkResult vk_device_set_lost(Vk *d, const char *) { d->lost = true; return VK_ERROR_DEVICE_LOST; }
VkResult submit_ibs(tu_device *, const gg_ib *, int) { return VK_SUCCESS; }
''' + cut(knl, 'struct win32_sync {', 'static VkResult\nsync_wait_many') + cut(knl, 'static VkResult\nqueue_submit(', 'static const struct tu_knl win32_knl') + '''
int main() {
  Pdev p{}; tu_device d{{false}, &p}; tu_queue q{&d, 9, 9}; win32_submit empty{};
  win32_sync binary{{}, unsignaled}; vk_sync_signal s{&binary.vk};
  CHECK(queue_submit(&q, &empty, nullptr, 0, &s, 1, nullptr) == VK_SUCCESS); CHECK(binary.fence == 9);
  struct { vk_sync vk; void *state; } timeline{{}, &p}; s.sync = &timeline.vk; d.vk.lost = true;
  VkResult r = queue_submit(&q, &empty, nullptr, 0, &s, 1, nullptr); CHECK(timeline.state == &p); CHECK(r == VK_ERROR_DEVICE_LOST);
  return 0;
}'''

failed = []
for name, src in tests.items():
    exe = out/f'fault_{name}'
    subprocess.run(['c++', '-std=c++20', '-g', '-w', '-fsanitize=address,undefined', '-x', 'c++', '-', '-o', exe], input=src, text=True, check=True)
    ok = subprocess.run([exe], timeout=20).returncode == 0
    print(f'fault {name}: {"PASS" if ok else "FAIL"}')
    if not ok:
        failed.append(name)
sys.exit(bool(failed))
