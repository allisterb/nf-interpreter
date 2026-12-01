//
// Copyright (c) .NET Foundation and Contributors
// See LICENSE file in the project root for full license information.
//

// Block storage for the posix host with the debugger (NANO_POSIX_ENABLE_DEBUGGER, task 0010): one RAM deployment
// region that a debugger erases and writes through the Monitor memory commands, the way it deploys to an MCU's
// flash. Its size is NANOCLR_DEPLOY_SIZE (the runner's --deploy-size), 16 MiB by default, in 64 KiB blocks, at block
// addresses from 0: they are offsets into the region, never pointers. Erased bytes are 0xFF. The region is not XIP:
// the CLR copies each deployed assembly into the managed heap when it loads it (CLRStartup.cpp,
// ContiguousBlockAssemblies), so rewriting the region never touches code that is running.
// The region lives for the process, so a ClrOnly reboot loads what was deployed.

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <memory>
#include <new>
#include <nanoHAL_v2.h>
#include <nanoPAL_BlockStorage.h>

namespace
{
const unsigned int c_blockSize = 64 * 1024;
const unsigned int c_defaultSize = 16 * 1024 * 1024;

std::unique_ptr<uint8_t[]> s_region;
unsigned int s_size;
BlockRange s_range;
BlockRegionInfo s_regionInfo;
DeviceBlockInfo s_deviceInfo;
IBlockStorageDevice s_interface;
BlockStorageDevice s_device;

// by its interface, not its address: Monitor_FlashSectorMap works on copies of the device record
bool IsOurs(const BlockStorageDevice *d)
{
    return d != nullptr && d->m_BSD == &s_interface;
}

bool InRegion(ByteAddress address, unsigned int length)
{
    return s_region && address <= s_size && length <= s_size - address;
}

DeviceBlockInfo *GetInfo(void *)
{
    return &s_deviceInfo;
}

bool Read(void *, ByteAddress address, unsigned int length, unsigned char *buffer)
{
    if (!InRegion(address, length) || buffer == nullptr)
    {
        return false;
    }

    memcpy(buffer, &s_region[address], length);
    return true;
}

bool Write(void *, ByteAddress address, unsigned int length, unsigned char *buffer, bool readModifyWrite)
{
    (void)readModifyWrite;

    if (!InRegion(address, length) || buffer == nullptr)
    {
        return false;
    }

    memcpy(&s_region[address], buffer, length);
    return true;
}

bool Memset(void *, ByteAddress address, unsigned char value, unsigned int length)
{
    if (!InRegion(address, length))
    {
        return false;
    }

    memset(&s_region[address], value, length);
    return true;
}

bool IsBlockErased(void *, ByteAddress address, unsigned int length)
{
    if (!InRegion(address, length))
    {
        return false;
    }

    for (unsigned int i = 0; i < length; i++)
    {
        if (s_region[address + i] != 0xFF)
        {
            return false;
        }
    }

    return true;
}

// erases the whole block holding the address
bool EraseBlock(void *, ByteAddress address)
{
    if (!InRegion(address, 1))
    {
        return false;
    }

    memset(&s_region[address - address % c_blockSize], 0xFF, c_blockSize);
    return true;
}

bool NoDeviceChange(void *)
{
    return true;
}

void SetPowerState(void *, unsigned int)
{
}

bool NotMapped(void *, unsigned int, unsigned int, ByteAddress *)
{
    return false;
}

// The region's size from NANOCLR_DEPLOY_SIZE: a whole number of blocks from 1 block to 256 MiB.
unsigned int RegionSize()
{
    const char *text = getenv("NANOCLR_DEPLOY_SIZE");
    if (text == nullptr || *text == '\0')
    {
        return c_defaultSize;
    }

    char *end = nullptr;
    const unsigned long long size = strtoull(text, &end, 10);
    if (*end != '\0' || size < c_blockSize || size > 256ULL * 1024 * 1024 || size % c_blockSize != 0)
    {
        return c_defaultSize;
    }

    return (unsigned int)size;
}
} // namespace

// ---------- BlockStorageList: the one device ----------

void BlockStorageList_Initialize()
{
}

bool BlockStorageList_InitializeDevices()
{
    return true;
}

bool BlockStorageList_UnInitializeDevices()
{
    return true;
}

bool BlockStorageList_AddDevice(BlockStorageDevice *p, IBlockStorageDevice *v, void *c, bool i)
{
    (void)p;
    (void)v;
    (void)c;
    (void)i;
    return false;
}

bool BlockStorageList_RemoveDevice(BlockStorageDevice *p, bool u)
{
    (void)p;
    (void)u;
    return false;
}

bool BlockStorageList_FindDeviceForPhysicalAddress(BlockStorageDevice **p, unsigned int a, ByteAddress *b)
{
    if (!InRegion(a, 1))
    {
        *p = nullptr;
        return false;
    }

    *p = &s_device;
    *b = a - a % c_blockSize;
    return true;
}

BlockStorageDevice *BlockStorageList_GetFirstDevice()
{
    return s_region ? &s_device : nullptr;
}

BlockStorageDevice *BlockStorageList_GetNextDevice(BlockStorageDevice *d)
{
    (void)d;
    return nullptr;
}

unsigned int BlockStorageList_GetNumDevices()
{
    return s_region ? 1 : 0;
}

// Called once per process (nanoCLR_RunWithStatus), so the region outlives ClrOnly reboots. Only a run with a debugger
// endpoint has one: QNX commits the memory at once, and nothing else can deploy.
void BlockStorage_AddDevices()
{
    const char *listen = getenv("NANOCLR_DEBUG_LISTEN");
    if (s_region || listen == nullptr || *listen == '\0')
    {
        return;
    }

    s_size = RegionSize();
    s_region.reset(new (std::nothrow) uint8_t[s_size]);
    if (!s_region)
    {
        fprintf(stderr, "error: no memory for the %u-byte deployment region: nothing can be deployed\n", s_size);
        return;
    }

    memset(s_region.get(), 0xFF, s_size);

    s_range = {BlockRange_BLOCKTYPE_DEPLOYMENT, 0, s_size / c_blockSize - 1};
    s_regionInfo = {(BlockRegionAttribute)0, 0, s_size / c_blockSize, c_blockSize, 1, &s_range};
    s_deviceInfo = {(MediaAttribute)0, 1, 1, &s_regionInfo};
    s_interface = {
        NoDeviceChange,
        NoDeviceChange,
        GetInfo,
        Read,
        Write,
        Memset,
        IsBlockErased,
        EraseBlock,
        SetPowerState,
        NotMapped};
    s_device = {&s_interface, &s_device};

    // what Monitor_MemoryMap reports as flash
    HalSystemConfig.FLASH1 = {0, s_size};
}

// ---------- BlockStorageDevice ----------

DeviceBlockInfo *BlockStorageDevice_GetDeviceInfo(BlockStorageDevice *d)
{
    return IsOurs(d) ? &s_deviceInfo : nullptr;
}

bool BlockStorageDevice_InitializeDevice(BlockStorageDevice *d)
{
    return IsOurs(d);
}

bool BlockStorageDevice_UninitializeDevice(BlockStorageDevice *d)
{
    return IsOurs(d);
}

bool BlockStorageDevice_Read(BlockStorageDevice *d, ByteAddress a, unsigned int n, unsigned char *b)
{
    return IsOurs(d) && Read(nullptr, a, n, b);
}

bool BlockStorageDevice_Write(BlockStorageDevice *d, ByteAddress a, unsigned int n, unsigned char *b, bool r)
{
    return IsOurs(d) && Write(nullptr, a, n, b, r);
}

bool BlockStorageDevice_Memset(BlockStorageDevice *d, ByteAddress a, unsigned char v, unsigned int n)
{
    return IsOurs(d) && Memset(nullptr, a, v, n);
}

bool BlockStorageDevice_IsBlockErased(BlockStorageDevice *d, ByteAddress a, unsigned int n)
{
    return IsOurs(d) && IsBlockErased(nullptr, a, n);
}

bool BlockStorageDevice_EraseBlock(BlockStorageDevice *d, ByteAddress a)
{
    return IsOurs(d) && EraseBlock(nullptr, a);
}

void BlockStorageDevice_SetPowerState(BlockStorageDevice *d, unsigned int s)
{
    (void)d;
    (void)s;
}

bool BlockStorageDevice_FindRegionFromAddress(BlockStorageDevice *d, ByteAddress a, unsigned int *ri, unsigned int *rgi)
{
    if (!IsOurs(d) || !InRegion(a, 1))
    {
        return false;
    }

    *ri = 0;
    *rgi = 0;
    return true;
}

bool BlockStorageDevice_FindForBlockUsage(
    BlockStorageDevice *d,
    unsigned int u,
    ByteAddress *a,
    unsigned int *ri,
    unsigned int *rgi)
{
    if (!IsOurs(d) || (u != BlockUsage_DEPLOYMENT && u != BlockUsage_ANY))
    {
        return false;
    }

    *a = 0;
    *ri = 0;
    *rgi = 0;
    return true;
}

bool BlockStorageDevice_FindNextUsageBlock(
    BlockStorageDevice *d,
    unsigned int u,
    ByteAddress *a,
    unsigned int *ri,
    unsigned int *rgi)
{
    // one range: there is a next one only from the start
    return *ri == 0 && *rgi == 0 && BlockStorageDevice_FindForBlockUsage(d, u, a, ri, rgi);
}

BlockStorageDevice *BlockStorageDevice_Next(BlockStorageDevice *d)
{
    (void)d;
    return nullptr;
}

BlockStorageDevice *BlockStorageDevice_Prev(BlockStorageDevice *d)
{
    (void)d;
    return nullptr;
}

bool BlockStorageDevice_GetMemoryMappedAddress(BlockStorageDevice *d, unsigned int ri, unsigned int rgi, ByteAddress *a)
{
    (void)d;
    (void)ri;
    (void)rgi;
    (void)a;
    return false;
}

// ---------- BlockStorageStream: the deployment region, read from start to end ----------

bool BlockStorageStream_InitializeWithBlockStorageDevice(BlockStorageStream *s, uint32_t u, BlockStorageDevice *d)
{
    if (!s_region || (d != nullptr && !IsOurs(d)) || (u != BlockUsage_DEPLOYMENT && u != BlockUsage_ANY))
    {
        return false;
    }

    memset(s, 0, sizeof(*s));
    s->Length = s_size;
    s->BlockLength = c_blockSize;
    s->Usage = u;
    s->CurrentUsage = BlockUsage_DEPLOYMENT;
    s->Device = &s_device;
    return true;
}

bool BlockStorageStream_Initialize(BlockStorageStream *s, uint32_t u)
{
    return BlockStorageStream_InitializeWithBlockStorageDevice(s, u, nullptr);
}

// copies into the caller's buffer: the region is not XIP
bool BlockStorageStream_Read(BlockStorageStream *s, unsigned char **b, unsigned int n)
{
    if (!IsOurs(s->Device) || b == nullptr || *b == nullptr || s->CurrentIndex > s->Length ||
        n > s->Length - s->CurrentIndex || !Read(nullptr, s->BaseAddress + s->CurrentIndex, n, *b))
    {
        return false;
    }

    s->CurrentIndex += n;
    return true;
}

bool BlockStorageStream_Seek(BlockStorageStream *s, unsigned int o, SeekOrigin r)
{
    int64_t index;
    switch (r)
    {
        case BlockStorageStream_SeekBegin:
            index = 0;
            break;
        case BlockStorageStream_SeekCurrent:
            index = s->CurrentIndex;
            break;
        case BlockStorageStream_SeekEnd:
            index = s->Length;
            break;
        default:
            return false;
    }

    // callers pass negative offsets as unsigned (CLRStartup.cpp seeks back over a header)
    index += (int32_t)o;
    if (index < 0 || index >= (int64_t)s->Length)
    {
        return false;
    }

    s->CurrentIndex = (unsigned int)index;
    return true;
}

bool BlockStorageStream_Write(BlockStorageStream *s, unsigned char *b, unsigned int n)
{
    (void)s;
    (void)b;
    (void)n;
    return false;
}

bool BlockStorageStream_Erase(BlockStorageStream *s, unsigned int n)
{
    (void)s;
    (void)n;
    return false;
}

bool BlockStorageStream_NextStream(BlockStorageStream *s)
{
    (void)s;
    return false;
}

bool BlockStorageStream_PrevStream(BlockStorageStream *s)
{
    (void)s;
    return false;
}

unsigned int BlockStorageStream_CurrentAddress(BlockStorageStream *s)
{
    return s->BaseAddress + s->CurrentIndex;
}
