#!/usr/bin/env python3
"""Actual Vulkan batch admission/fence bodies with counted Vulkan/VMA doubles.

Uses the repository's Vulkan types, without loading a driver or creating a device.
Tests ordered completion, failure ownership and no per-upload fence waits, and
that resources retired while an upload may still name them are kept, not waited for,
and that one frame frees only as many as it has time for.
"""
from pathlib import Path
import argparse, hashlib, importlib.util, json, os, shutil, subprocess, tempfile

ROOT = Path(__file__).resolve().parents[2]
SUPPORT = r'''
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <stdexcept>
#include <vector>
using VmaAllocation=void*;
using vkImmediateRecord_t=void(*)(VkCommandBuffer,void*);
enum{RDP_WAIT_FAILED,RDP_RECORD_FAILED,RDP_SUBMIT_FAILED};
const int VK_MAX_UPLOAD_BATCH_STAGING=2;
const int VK_UPLOAD_RING_SLOTS=2;
const VkDeviceSize VK_UPLOAD_BATCH_BYTE_BUDGET=64;
struct vkUploadSlot_t {
 VkCommandBuffer commandBuffer=(VkCommandBuffer)2;
 VkFence fence=(VkFence)4;
 VkCommandBuffer transferCommandBuffer=VK_NULL_HANDLE;
 VkFence transferFence=VK_NULL_HANDLE;
 VkSemaphore transferDoneSemaphore=VK_NULL_HANDLE;
 bool transferUsed=false;
 VkBuffer ringBuffer=VK_NULL_HANDLE;
 VmaAllocation ringAllocation=nullptr;
 void* ringMapped=nullptr;
 VkDeviceSize ringCapacity=0,ringUsed=0;
 int ringAllocs=0;
 uint64_t serial=0;
 bool open=false,inFlight=false;
 int numOverflow=0;
 VkDeviceSize overflowBytes=0;
 VkBuffer overflowBuffers[VK_MAX_UPLOAD_BATCH_STAGING]{};
 VmaAllocation overflowAllocations[VK_MAX_UPLOAD_BATCH_STAGING]{};
};
const int VK_FRAMES_IN_FLIGHT=2;
const int VK_MAX_DEFERRED_DESTROYS=2;
struct vkDeferredDestroy_t{VkImage image;VkImageView view,secondaryView;VkBuffer buffer;VmaAllocation allocation;uint64_t uploadSerial;};
template<class T>struct idList{std::vector<T> v;int Num()const{return(int)v.size();}void Append(const T&x){v.push_back(x);}void Clear(){v.clear();}void SetNum(int n,bool=true){v.resize(n);}T&operator[](int i){return v.at(i);}};
struct Cvar{bool on=false;bool GetBool()const{return on;}}r_vkWaitForUploads;
struct NumberCvar{int value=2;int GetInteger()const{return value;}}r_vkDestroyMsec;
static unsigned long long vkDestroyDeadline=0,clockUs=1,freeUs=0;
static unsigned long long R_RendererMetrics_CpuClock(){return clockUs;}
enum renderStall_t{RENDER_STALL_UPLOAD};
struct frameStallScope_t{explicit frameStallScope_t(renderStall_t,const char*cause=nullptr){(void)cause;}};
struct VmaAllocationInfo{VkDeviceSize size;};
struct Context {
 VkDevice device=(VkDevice)1;
 VkQueue graphicsQueue=(VkQueue)3,transferQueue=VK_NULL_HANDLE;
 void* allocator=nullptr;
 bool dedicatedTransferQueueActive=false;
 vkUploadSlot_t uploadSlots[VK_UPLOAD_RING_SLOTS]{};
 int uploadActiveSlot=0;
 bool uploadBatchOpen=false,uploadBatchInFlight=false,presentationBlocked=false;
 uint64_t uploadBatchSerial=0,uploadBatchCompletedSerial=0;
 int numUploadBatchPending=0,numUploadBatchInFlight=0;
 VkDeviceSize uploadBatchPendingBytes=0;
 int recordingSlot=0;
 vkDeferredDestroy_t deferredDestroys[VK_FRAMES_IN_FLIGHT][VK_MAX_DEFERRED_DESTROYS]{};
 int numDeferredDestroys[VK_FRAMES_IN_FLIGHT]{};
}vkCtx;
static idList<vkDeferredDestroy_t> vkDeferredDestroyOverflow[VK_FRAMES_IN_FLIGHT],vkUploadHeldDestroys;
static VkDeviceSize vkUploadHeldBytes=0;static const VkDeviceSize VK_UPLOAD_HELD_LIMIT=100;
static int vkDeferredDestroyPeakSlot=0;static uint64_t vkDeferredDestroyFlushedTotal=0;
static std::vector<uintptr_t> images;
static void vkDestroyImageView(VkDevice,VkImageView,const void*){}
static void vmaDestroyImage(void*,VkImage image,VmaAllocation){images.push_back((uintptr_t)image);clockUs+=freeUs;}
static void vmaGetAllocationInfo(void*,VmaAllocation allocation,VmaAllocationInfo* info){info->size=(VkDeviceSize)(uintptr_t)allocation;}
static int checks=0,native=0,waits=0,resets=0,destroys=0,records=0,failure=0;
static uint64_t serial=0;static bool exhausted=false,driftWait=false,driftReset=false,driftDestroy=false;
#define TEST(x)do{++checks;if(!(x))throw std::runtime_error(#x);}while(0)
uint64_t R_ImagePolicyNewResourceIdentity()noexcept{return exhausted?0:++serial;}
static void R_RenderThread_Sync(const char*){} // no render thread in this harness
static void VK_Checkpoint_Set(VkCommandBuffer,const char*,bool,int=-1,bool=false){}
void VK_Device_BlockPresentation(int,VkResult,const char*){vkCtx.presentationBlocked=true;}
VkResult vmaFlushAllocation(void*,VmaAllocation,VkDeviceSize,VkDeviceSize){++native;return VK_SUCCESS;}
VkResult vkWaitForFences(VkDevice,uint32_t,const VkFence*,VkBool32,uint64_t){++native;++waits;if(driftWait)++vkCtx.uploadSlots[0].serial;return failure==1?VK_ERROR_DEVICE_LOST:VK_SUCCESS;}
VkResult vkResetFences(VkDevice,uint32_t,const VkFence*){++native;++resets;if(driftReset)vkCtx.device=(VkDevice)7;return failure==2?VK_ERROR_DEVICE_LOST:VK_SUCCESS;}
void vmaDestroyBuffer(void*,VkBuffer,VmaAllocation){++native;++destroys;if(driftDestroy)++vkCtx.uploadSlots[0].serial;}
VkResult vkEndCommandBuffer(VkCommandBuffer){++native;return failure==3?VK_ERROR_DEVICE_LOST:VK_SUCCESS;}
VkResult vkQueueSubmit(VkQueue,uint32_t,const VkSubmitInfo*,VkFence){++native;return failure==4?VK_ERROR_DEVICE_LOST:VK_SUCCESS;}
VkResult vkResetCommandBuffer(VkCommandBuffer,VkCommandBufferResetFlags){++native;return failure==5?VK_ERROR_DEVICE_LOST:VK_SUCCESS;}
VkResult vkBeginCommandBuffer(VkCommandBuffer,const VkCommandBufferBeginInfo*){++native;return failure==6?VK_ERROR_DEVICE_LOST:VK_SUCCESS;}
static void Record(VkCommandBuffer,void*){++records;}
'''
MAIN = r'''
static void Reset(){vkCtx={};vkCtx.uploadSlots[1].commandBuffer=(VkCommandBuffer)12;vkCtx.uploadSlots[1].fence=(VkFence)14;native=waits=resets=destroys=records=failure=0;exhausted=driftWait=driftReset=driftDestroy=false;}
static bool Admit(uint64_t& batch,VkDeviceSize bytes=8){return VK_Device_BatchedUpload(Record,nullptr,(VkBuffer)5,(void*)6,bytes,&batch);}
int main(){try{
 Reset();uint64_t a=999,b=998,c=997;TEST(Admit(a));TEST(a&&a!=999&&records==1&&waits==0&&vkCtx.uploadBatchOpen);
 TEST(vkCtx.uploadBatchCompletedSerial==0);TEST(Admit(b));TEST(a==b&&waits==0&&records==2);
 TEST(vkCtx.uploadBatchInFlight&&!vkCtx.uploadBatchOpen&&vkCtx.numUploadBatchPending==0&&vkCtx.numUploadBatchInFlight==2);
 TEST(vkCtx.uploadBatchCompletedSerial==0);VK_Device_WaitUploadBatch();
 TEST(vkCtx.uploadBatchCompletedSerial==a&&waits==1&&resets==1&&destroys==2&&!vkCtx.uploadBatchInFlight);
 TEST(Admit(b));TEST(b>a&&vkCtx.uploadBatchCompletedSerial==a&&waits==1);VK_Device_FlushUploadBatch();
 TEST(vkCtx.uploadBatchCompletedSerial==a);VK_Device_WaitUploadBatch();TEST(vkCtx.uploadBatchCompletedSerial==b);
 const int previous=native;VK_Device_WaitUploadBatch();TEST(native==previous);
 for(int f=1;f<=6;++f){Reset();a=991;
  if(f<=4){TEST(Admit(a));failure=f;VK_Device_FlushUploadBatch();if(f<=2)VK_Device_WaitUploadBatch();}
  else {failure=f;TEST(!Admit(a));TEST(a==991&&records==0);}
  TEST(vkCtx.presentationBlocked&&vkCtx.uploadBatchCompletedSerial==0&&destroys==0);
  const int stopped=native;b=992;TEST(!Admit(b)&&b==992);VK_Device_FlushUploadBatch();VK_Device_WaitUploadBatch();TEST(native==stopped);
  if(f==1)TEST(resets==0);if(f==3||f==4)TEST(vkCtx.uploadSlots[vkCtx.uploadActiveSlot].numOverflow==1); // Staging remains owned after uncertain submit.
 }
 // Double-buffered ring rotates to the second slot without waiting, then retires the oldest slot once all slots are in flight.
 Reset();TEST(Admit(a,64));TEST(vkCtx.uploadBatchInFlight&&waits==0);TEST(Admit(b,64));TEST(b>a&&waits==0&&records==2);
 failure=1;c=993;TEST(!Admit(c)&&c==993);TEST(records==2&&destroys==0);
 Reset();exhausted=true;a=994;TEST(!Admit(a)&&a==994);TEST(native==0&&records==0&&vkCtx.numUploadBatchPending==0&&vkCtx.presentationBlocked);
 Reset();vkCtx.device=VK_NULL_HANDLE;a=995;TEST(!Admit(a)&&a==995&&native==0);
 Reset();TEST(Admit(a));failure=4;TEST(Admit(b));TEST(b==a&&vkCtx.presentationBlocked&&vkCtx.uploadSlots[vkCtx.uploadActiveSlot].numOverflow==2&&destroys==0);
 for(int drift=0;drift<3;++drift){Reset();TEST(Admit(a));VK_Device_FlushUploadBatch();driftWait=drift==0;driftReset=drift==1;driftDestroy=drift==2;
  VK_Device_WaitUploadBatch();TEST(vkCtx.presentationBlocked&&vkCtx.uploadBatchCompletedSerial==0);
  if(drift==0)TEST(resets==0);if(drift<2)TEST(destroys==0);}
 // Retired resources outlive the upload batch that may name them, in order and without a wait.
 const auto Retire=[](int slot,uintptr_t image,uintptr_t bytes){vkCtx.recordingSlot=slot;VK_Device_DeferDestroy((VkImage)image,VK_NULL_HANDLE,VK_NULL_HANDLE,(VmaAllocation)bytes,VK_NULL_HANDLE);};
 const auto Clean=[]{Reset();vkCtx.allocator=(void*)1;images.clear();vkUploadHeldDestroys.Clear();vkUploadHeldBytes=0;for(auto&list:vkDeferredDestroyOverflow)list.Clear();r_vkWaitForUploads.on=false;r_vkDestroyMsec.value=2;freeUs=0;};
 Clean();Retire(0,1,10);VK_Device_FlushDeferredDestroys(0);TEST(images==std::vector<uintptr_t>({1})&&waits==0); // no upload at all
 Clean();TEST(Admit(a));Retire(0,1,10);Retire(0,2,10);Retire(0,3,10);VK_Device_FlushDeferredDestroys(1);TEST(images.empty());
 VK_Device_FlushDeferredDestroys(0);TEST(images.empty()&&waits==0&&vkCtx.uploadBatchOpen&&vkUploadHeldBytes==30&&vkUploadHeldDestroys.Num()==3);
 VK_Device_FlushUploadBatch();TEST(Admit(b));Retire(1,4,10);VK_Device_FlushDeferredDestroys(1);TEST(images.empty()&&waits==0&&vkUploadHeldDestroys.Num()==4);
 TEST(VK_Device_RetireUploadSlot(0));VK_Device_FlushDeferredDestroys(0);TEST(images==std::vector<uintptr_t>({1,2,3})&&vkUploadHeldBytes==10); // batch a is done, b is not
 VK_Device_FlushUploadBatch();TEST(VK_Device_RetireUploadSlot(1));VK_Device_FlushDeferredDestroys(1);TEST(images==std::vector<uintptr_t>({1,2,3,4})&&vkUploadHeldDestroys.Num()==0&&vkUploadHeldBytes==0);
 Clean();TEST(Admit(a));Retire(0,1,60);Retire(0,2,60);VK_Device_FlushDeferredDestroys(0);TEST(waits==1&&images.size()==2&&vkUploadHeldBytes==0); // past the limit the frame waits
 Clean();r_vkWaitForUploads.on=true;TEST(Admit(a));VK_Device_FlushDeferredDestroys(0);TEST(waits==0);Retire(0,1,1);VK_Device_FlushDeferredDestroys(0);TEST(waits==1&&images.size()==1);
 Clean();TEST(Admit(a));Retire(0,1,10);VK_Device_FlushDeferredDestroys(0);TEST(images.empty());VK_Device_ReleaseUploadHeldDestroys(true);TEST(images.size()==1&&waits==0); // shutdown abandons the batch
 // A driver that takes long to free gets 2 ms of a frame, the next frames go on, and the limit on what is kept holds without a wait.
 Clean();freeUs=900;for(uintptr_t i=1;i<=5;++i)Retire(0,i,10);VK_Device_FlushDeferredDestroys(0);TEST(images==std::vector<uintptr_t>({1,2,3})&&vkUploadHeldBytes==20);
 VK_Device_FlushDeferredDestroys(1);TEST(images==std::vector<uintptr_t>({1,2,3,4,5})&&vkUploadHeldBytes==0&&waits==0);
 Clean();freeUs=5000;for(uintptr_t i=1;i<=3;++i)Retire(0,i,10);for(int frame=1;frame<=3;++frame){VK_Device_FlushDeferredDestroys(0);TEST(images.size()==(size_t)frame);} // one always goes
 Clean();freeUs=900;r_vkDestroyMsec.value=0;for(uintptr_t i=1;i<=5;++i)Retire(0,i,10);VK_Device_FlushDeferredDestroys(0);TEST(images.size()==5);
 Clean();freeUs=900;for(uintptr_t i=1;i<=6;++i)Retire(0,i,40);VK_Device_FlushDeferredDestroys(0);TEST(images.size()==6&&vkUploadHeldBytes==0&&waits==0);
 // A forced-flush failure still reports admission: the queue owns staging, so the caller must not free it twice.
 std::printf("actual Vulkan consumed upload batches: %d checks passed\n",checks);return 0;
}catch(const std::exception& e){std::fprintf(stderr,"FAIL: %s\n",e.what());return 1;}}
'''


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--repository', type=Path, default=ROOT)
    parser.add_argument('--engine-repository', type=Path, default=None)
    parser.add_argument('--sanitize', action='store_true')
    parser.add_argument('--mutations', action='store_true')
    parser.add_argument('--compiler')
    args = parser.parse_args()
    root = args.repository.resolve()
    engine = (args.engine_repository or root).resolve()
    helper = root/'tools/tests/renderer_consumed_policy.py'
    spec = importlib.util.spec_from_file_location('consumed', helper)
    module = importlib.util.module_from_spec(spec); spec.loader.exec_module(module)
    source = root/'src/renderer/Vulkan/VulkanDevice.cpp'
    header = root/'src/renderer/Vulkan/VulkanDevice.h'
    paths = [source, header, helper, root/'tools/tests/renderer_consumed_upload_batches.py']
    def hashes(): return {str(p): hashlib.sha256(p.read_bytes()).hexdigest() for p in paths}
    before = hashes()
    text = source.read_text()
    bodies = '\n'.join(module.method(text, sig) for sig in [
        'static void VK_Device_SyncUploadSummary(',
        'static int VK_Device_FindOldestInFlightSlot(',
        'static bool VK_Device_RetireUploadSlot(',
        'static bool VK_Device_EnsureOpenUploadSlot(',
        'void VK_Device_WaitUploadBatch(',
        'void VK_Device_FlushUploadBatch(',
        'bool VK_Device_BatchedUpload(',
        'bool VK_Device_IsUploadBatchComplete(',
        'void VK_Device_DeferDestroy(',
        'static void VK_Device_StartDestroyTime(',
        'static bool VK_Device_DestroyTimeIsUp(',
        'static VkDeviceSize VK_Device_DeferredBytes(',
        'static void VK_Device_DestroyDeferred(',
        'static void VK_Device_ReleaseUploadHeldDestroys( bool all ) {',
        'void VK_Device_FlushDeferredDestroys(',
    ])
    assert 'uint64_t* acceptedBatch = nullptr' in header.read_text()
    cases = [('actual', bodies, False)]
    if args.mutations:
        changes = [
            ('complete-on-admission', '*acceptedBatch = slot.serial;', '*acceptedBatch = slot.serial; vkCtx.uploadBatchCompletedSerial = slot.serial;'),
            ('complete-old-batch', 'vkCtx.uploadBatchCompletedSerial = completedBatch;', 'vkCtx.uploadBatchCompletedSerial = 1;'),
            ('skip-wait', 'vkWaitForFences( vkCtx.device, waitFenceCount, waitFences, VK_TRUE, UINT64_MAX )', 'VK_SUCCESS'),
            ('ignore-wait-failure', 'if ( res != VK_SUCCESS ) { VK_Device_BlockPresentation( RDP_WAIT_FAILED, res, "upload fence wait" ); return false; }', '(void)0;'),
            ('missing-marker', 'if ( acceptedBatch ) {\n\t\t*acceptedBatch = slot.serial;\n\t}', '(void)acceptedBatch;'),
            ('batch-token-reuse', 'const uint64_t nextBatch = R_ImagePolicyNewResourceIdentity();', 'const uint64_t nextBatch = 1;'),
            ('destroy-named-by-upload', 'if ( VK_Device_IsUploadBatchComplete( entry.uploadSerial ) && ', 'if ( '),
            ('free-without-limit', 'R_RendererMetrics_CpuClock() >= vkDestroyDeadline', 'false'),
            ('kept-without-limit', '\tvkDestroyDeadline = 0;\n\tif ( vkUploadHeldBytes > VK_UPLOAD_HELD_LIMIT ) {', '\tif ( false ) {'),
            ('unbounded-held-memory', 'vkUploadHeldBytes > VK_UPLOAD_HELD_LIMIT || ', ''),
            ('retired-without-batch', 'entry.uploadSerial = vkCtx.uploadBatchOpen || vkCtx.uploadBatchInFlight ? vkCtx.uploadBatchSerial : 0;', 'entry.uploadSerial = 0;'),
            ('false-after-owned-flush', '\t\tVK_Device_FlushUploadBatch();\n\t}\n\treturn true;\n}', '\t\tVK_Device_FlushUploadBatch();\n\t}\n\treturn !vkCtx.presentationBlocked;\n}'),
        ]
        for tag, old, new in changes:
            assert old in bodies
            cases.append((tag, bodies.replace(old, new, 1), True))
    compiler = args.compiler or next((p for n in ['clang++', 'g++', 'c++'] if (p := shutil.which(n))), None); assert compiler
    out = Path(tempfile.mkdtemp(prefix='consumed-batches-', dir=root/'.tmp'))
    env = dict(os.environ, TEMP=str(out), TMP=str(out), TMPDIR=str(out))
    records = []; status = 'failed'
    try:
        for tag, body, rejected in cases:
            cpp = out/(tag+'.cpp'); cpp.write_text(SUPPORT+body+MAIN)
            binary = out/(tag+'.exe')
            command = [compiler, '-std=c++20', '-I', str(engine/'src/external/vulkan/include')]
            if args.sanitize: command += ['-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-g', '-no-pie']
            command += [str(cpp), '-o', str(binary)]
            if Path(compiler).stem.lower() in ['cl', 'clang-cl']:
                if args.sanitize: raise RuntimeError('Use GCC/Clang Unix-style driver for sanitizers')
                command = [compiler, '/nologo', '/std:c++20', '/EHsc', '/MTd', '/D_DEBUG', '/D_ITERATOR_DEBUG_LEVEL=2', '/I'+str(engine/'src/external/vulkan/include'), str(cpp), '/Fe:'+str(binary), '/Fo:'+str(out/(tag+'.obj'))]
            for stage, call in [('compile', command), ('run', [str(binary)])]:
                result = subprocess.run(call, cwd=out, env=env, timeout=90, capture_output=True, text=True)
                log = out/(tag+'-'+stage+'.log'); log.write_text(result.stdout+result.stderr)
                records.append({'case': tag, 'stage': stage, 'command': call, 'exit_code': result.returncode, 'expected_rejection': stage == 'run' and rejected, 'log': str(log), 'log_sha256': hashlib.sha256(log.read_bytes()).hexdigest()})
                if stage == 'compile' and result.returncode or stage == 'run' and (result.returncode != 0) != rejected: raise RuntimeError(str(log))
                if stage == 'run': print(tag+': '+('rejected compiled mutation' if rejected else result.stdout.strip()))
        status = 'passed'
    finally:
        after = hashes()
        if before != after: status = 'source_changed'
        generated = {str(p): hashlib.sha256(p.read_bytes()).hexdigest() for p in out.iterdir() if p.suffix in ['.cpp', '.exe']}
        (out/'result.json').write_text(json.dumps({'status': status, 'files_before': before, 'files_after': after, 'records': records, 'generated': generated, 'limitations': __doc__}, indent=2)+'\n')
        print(out/'result.json')
    if status != 'passed': raise SystemExit(1)


if __name__ == '__main__':
    main()
