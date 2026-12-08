//
// Copyright (c) .NET Foundation and Contributors
// See LICENSE file in the project root for full license information.
//

// QClr.Qnx.NativeDiagnostics natives: this process's threads and times from procfs (QCLR task 0016, step 3). A
// process reads its own /proc entry without extra abilities. Each call opens /proc/self/ctl and messages procnto.

#include "QClr_Qnx.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <devctl.h>
#include <sys/neutrino.h>
#include <sys/procfs.h>

namespace
{
// An I8 array argument, or nullptr.
CLR_RT_HeapBlock_Array *Values(CLR_RT_HeapBlock &argument)
{
    CLR_RT_HeapBlock_Array *array = argument.DereferenceArray();
    return array != nullptr && array->m_typeOfElement == DATATYPE_I8 ? array : nullptr;
}

// /proc/self/ctl, or -1 with errno set.
int OpenControl()
{
    return open("/proc/self/ctl", O_RDONLY);
}
} // namespace

HRESULT Library_QClr_Qnx_QClr_Qnx_NativeDiagnostics::Process___STATIC__I4__SZARRAY_I8(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    CLR_RT_HeapBlock_Array *values = Values(stack.Arg0());
    if (values == nullptr)
    {
        NANOCLR_SET_AND_LEAVE(CLR_E_INVALID_PARAMETER);
    }

    {
        const int fd = OpenControl();
        if (fd == -1)
        {
            stack.SetResult_I4(errno);
            NANOCLR_SET_AND_LEAVE(S_OK);
        }

        debug_process_t info;
        memset(&info, 0, sizeof(info));
        int error;
        do
        {
            error = devctl(fd, DCMD_PROC_INFO, &info, sizeof(info), nullptr);
        } while (error == EINTR);
        close(fd);
        if (error != EOK)
        {
            stack.SetResult_I4(error);
            NANOCLR_SET_AND_LEAVE(S_OK);
        }

        struct _clockperiod period = {};
        ClockPeriod(CLOCK_REALTIME, nullptr, &period, 0);
        timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);

        const int64_t all[] = {
            (int64_t)info.pid,
            (int64_t)period.nsec,
            (int64_t)info.utime,
            (int64_t)info.stime,
            (int64_t)info.private_mem,
            (int64_t)info.num_threads,
            (int64_t)pthread_self(),
            (int64_t)now.tv_sec * 1000000000 + now.tv_nsec,
        };

        int64_t *out = (int64_t *)values->GetFirstElement();
        for (CLR_UINT32 i = 0; i < values->m_numOfElements && i < ARRAYSIZE(all); i++)
        {
            out[i] = all[i];
        }

        stack.SetResult_I4(0);
    }

    NANOCLR_NOCLEANUP();
}

HRESULT Library_QClr_Qnx_QClr_Qnx_NativeDiagnostics::Threads___STATIC__I4__SZARRAY_I8(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    // tid, state, priority, assigned priority, policy, last CPU, CPU time, start time: ThreadSnapshot.Count.
    constexpr CLR_UINT32 c_fields = 8;

    CLR_RT_HeapBlock_Array *values = Values(stack.Arg0());
    if (values == nullptr)
    {
        NANOCLR_SET_AND_LEAVE(CLR_E_INVALID_PARAMETER);
    }

    {
        const int fd = OpenControl();
        if (fd == -1)
        {
            stack.SetResult_I4(-errno);
            NANOCLR_SET_AND_LEAVE(S_OK);
        }

        int64_t *out = (int64_t *)values->GetFirstElement();
        CLR_INT32 found = 0;
        debug_thread_t status;
        int error = EOK;

        // Each call returns the first thread with a tid at or above the one asked for, and ESRCH past the last
        // (measured, tools/qnx-diag/qnx_diag_layout.c). Any other error fails the whole call: a short list would look
        // like a complete one.
        for (pthread_t next = 1;;)
        {
            memset(&status, 0, sizeof(status));
            status.tid = next;
            do
            {
                error = devctl(fd, DCMD_PROC_TIDSTATUS, &status, sizeof(status), nullptr);
            } while (error == EINTR);

            if (error != EOK)
            {
                break;
            }

            const CLR_UINT32 at = (CLR_UINT32)found * c_fields;
            if (at + c_fields <= values->m_numOfElements)
            {
                out[at] = status.tid;
                out[at + 1] = status.state;
                out[at + 2] = status.priority;
                out[at + 3] = status.real_priority;
                out[at + 4] = status.policy;
                out[at + 5] = status.last_cpu;
                out[at + 6] = (int64_t)status.sutime;
                out[at + 7] = (int64_t)status.start_time;
            }

            found++;
            next = status.tid + 1;
        }

        close(fd);
        stack.SetResult_I4(error == ESRCH ? found : -error);
    }

    NANOCLR_NOCLEANUP();
}

HRESULT Library_QClr_Qnx_QClr_Qnx_NativeDiagnostics::ThreadName___STATIC__STRING__I4(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    char name[_NTO_THREAD_NAME_MAX + 1] = {};
    if (pthread_getname_np((pthread_t)stack.Arg0().NumericByRef().s4, name, sizeof(name)) == EOK && name[0] != '\0')
    {
        NANOCLR_SET_AND_LEAVE(stack.SetResult_String(name));
    }

    stack.TopValue().SetObjectReference(nullptr);

    NANOCLR_NOCLEANUP();
}
