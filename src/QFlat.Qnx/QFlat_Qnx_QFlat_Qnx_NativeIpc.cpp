//
// Copyright (c) .NET Foundation and Contributors
// See LICENSE file in the project root for full license information.
//

// QFlat.Qnx.NativeIpc natives over QnxIpc.h. Receive and Send park their managed thread in WaitEvents on
// Event_QnxIpc and are re-entered when a native thread sets SYSTEM_EVENT_FLAG_QNX_IPC; they re-check their own
// state, since the event is shared by every channel and connection.

#include "QFlat_Qnx.h"
#include "QnxIpc.h"

namespace
{
    // An array argument of the element type with at least minimum elements, or nullptr.
    CLR_RT_HeapBlock_Array *Array(CLR_RT_HeapBlock &argument, CLR_UINT8 type, CLR_UINT32 minimum)
    {
        CLR_RT_HeapBlock_Array *array = argument.DereferenceArray();
        if (array == nullptr || array->m_typeOfElement != type || array->m_numOfElements < minimum)
        {
            return nullptr;
        }

        return array;
    }

    HRESULT Park(CLR_RT_StackFrame &stack)
    {
        const CLR_INT64 forever = TIMEOUT_INFINITE;
        bool signalled;
        return g_CLR_RT_ExecutionEngine.WaitEvents(stack.m_owningThread, forever, Event_QnxIpc, signalled);
    }
} // namespace

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeIpc::ChannelCreate___STATIC__I4__STRING__I4__SZARRAY_I4(
    CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    int handle = 0;
    int pid = 0;
    int chid = 0;
    int error;
    CLR_RT_HeapBlock_Array *ids = Array(stack.Arg2(), DATATYPE_I4, 2);
    if (ids == nullptr)
    {
        NANOCLR_SET_AND_LEAVE(CLR_E_INVALID_PARAMETER);
    }

    error = QnxIpc::ChannelCreate(stack.Arg0().RecoverString(), stack.Arg1().NumericByRef().s4, handle, pid, chid);
    if (error == 0)
    {
        ((CLR_INT32 *)ids->GetFirstElement())[0] = pid;
        ((CLR_INT32 *)ids->GetFirstElement())[1] = chid;
    }

    stack.SetResult_I4(error == 0 ? handle : -error);

    NANOCLR_NOCLEANUP();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeIpc::ChannelClose___STATIC__VOID__I4(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    QnxIpc::ChannelClose(stack.Arg0().NumericByRef().s4);

    NANOCLR_NOCLEANUP_NOLABEL();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeIpc::Receive___STATIC__I4__I4__SZARRAY_I8(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    QnxIpc::Header header;
    int kind;
    CLR_INT64 *values;
    CLR_RT_HeapBlock_Array *array = Array(stack.Arg1(), DATATYPE_I8, 6);
    if (array == nullptr)
    {
        NANOCLR_SET_AND_LEAVE(CLR_E_INVALID_PARAMETER);
    }

    while ((kind = QnxIpc::Take(stack.Arg0().NumericByRef().s4, header)) == QnxIpc::Kind_None)
    {
        NANOCLR_CHECK_HRESULT(Park(stack));
    }

    values = (CLR_INT64 *)array->GetFirstElement();
    values[0] = header.id;
    values[1] = header.value;
    values[2] = header.pid;
    values[3] = header.tid;
    values[4] = (CLR_INT64)header.receivedNs;
    values[5] = header.priority;
    stack.SetResult_I4(kind);

    NANOCLR_NOCLEANUP();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeIpc::ReadMessage___STATIC__I4__I4__I4__SZARRAY_U1(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    CLR_RT_HeapBlock_Array *buffer = Array(stack.Arg2(), DATATYPE_U1, 0);
    if (buffer == nullptr)
    {
        NANOCLR_SET_AND_LEAVE(CLR_E_INVALID_PARAMETER);
    }

    stack.SetResult_I4(QnxIpc::ReadMessage(
        stack.Arg0().NumericByRef().s4,
        stack.Arg1().NumericByRef().s4,
        buffer->GetFirstElement(),
        buffer->m_numOfElements));

    NANOCLR_NOCLEANUP();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeIpc::Reply___STATIC__I4__I4__I4__I4__SZARRAY_U1__I4(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    CLR_RT_HeapBlock_Array *data = stack.Arg3().DereferenceArray();
    const CLR_INT32 length = stack.Arg4().NumericByRef().s4;
    if (length < 0 || (data == nullptr && length != 0) ||
        (data != nullptr && (data->m_typeOfElement != DATATYPE_U1 || (CLR_UINT32)length > data->m_numOfElements)))
    {
        NANOCLR_SET_AND_LEAVE(CLR_E_INVALID_PARAMETER);
    }

    stack.SetResult_I4(QnxIpc::Reply(
        stack.Arg0().NumericByRef().s4,
        stack.Arg1().NumericByRef().s4,
        stack.Arg2().NumericByRef().s4,
        data == nullptr ? nullptr : data->GetFirstElement(),
        (size_t)length));

    NANOCLR_NOCLEANUP();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeIpc::Error___STATIC__I4__I4__I4__I4(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    stack.SetResult_I4(
        QnxIpc::Error(stack.Arg0().NumericByRef().s4, stack.Arg1().NumericByRef().s4, stack.Arg2().NumericByRef().s4));

    NANOCLR_NOCLEANUP_NOLABEL();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeIpc::ConnectName___STATIC__I4__STRING(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    int handle = 0;
    int error;
    const char *name = stack.Arg0().RecoverString();
    FAULT_ON_NULL_ARG(name);

    error = QnxIpc::ConnectName(name, handle);
    stack.SetResult_I4(error == 0 ? handle : -error);

    NANOCLR_NOCLEANUP();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeIpc::ConnectChannel___STATIC__I4__I4__I4(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    int handle = 0;
    const int error = QnxIpc::ConnectChannel(stack.Arg0().NumericByRef().s4, stack.Arg1().NumericByRef().s4, handle);
    stack.SetResult_I4(error == 0 ? handle : -error);

    NANOCLR_NOCLEANUP_NOLABEL();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeIpc::Disconnect___STATIC__VOID__I4(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    QnxIpc::Disconnect(stack.Arg0().NumericByRef().s4);

    NANOCLR_NOCLEANUP_NOLABEL();
}

// The operation pointer lives in eval-stack slot 0 between entries (m_customState 1). A thread aborted while
// parked here leaks it: the worker still completes the send.
HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeIpc::Send___STATIC__I4__I4__SZARRAY_U1__I4__SZARRAY_U1__SZARRAY_I4(
    CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    void *operation = nullptr;
    int error;
    int result = 0;
    CLR_RT_HeapBlock_Array *message = Array(stack.Arg1(), DATATYPE_U1, 0);
    const CLR_INT32 length = stack.Arg2().NumericByRef().s4;
    CLR_RT_HeapBlock_Array *reply = stack.Arg3().DereferenceArray();
    CLR_RT_HeapBlock_Array *status = Array(stack.Arg4(), DATATYPE_I4, 1);
    if (message == nullptr || status == nullptr || length < 0 || (CLR_UINT32)length > message->m_numOfElements)
    {
        NANOCLR_SET_AND_LEAVE(CLR_E_INVALID_PARAMETER);
    }

    if (reply != nullptr && reply->m_typeOfElement != DATATYPE_U1)
    {
        NANOCLR_SET_AND_LEAVE(CLR_E_INVALID_PARAMETER);
    }

    if (stack.m_customState == 0)
    {
        error = QnxIpc::SendBegin(
            stack.Arg0().NumericByRef().s4,
            message->GetFirstElement(),
            (size_t)length,
            reply == nullptr ? 0 : reply->m_numOfElements,
            operation);
        if (error != 0)
        {
            stack.SetResult_I4(error);
            NANOCLR_SET_AND_LEAVE(S_OK);
        }

        stack.PushValueAndClear().SetInteger((CLR_INT64)(intptr_t)operation);
        stack.m_customState = 1;
    }

    operation = (void *)(intptr_t)stack.m_evalStack[0].NumericByRef().s8;
    while (QnxIpc::SendWaiting(operation))
    {
        NANOCLR_CHECK_HRESULT(Park(stack));
    }

    error = QnxIpc::SendEnd(
        operation,
        reply == nullptr ? nullptr : reply->GetFirstElement(),
        reply == nullptr ? 0 : reply->m_numOfElements,
        result);
    stack.PopValue();
    ((CLR_INT32 *)status->GetFirstElement())[0] = result;
    stack.SetResult_I4(error);

    NANOCLR_NOCLEANUP();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeIpc::SendPulse___STATIC__I4__I4__I4__I4__I4(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    stack.SetResult_I4(QnxIpc::SendPulse(
        stack.Arg0().NumericByRef().s4,
        stack.Arg1().NumericByRef().s4,
        stack.Arg2().NumericByRef().s4,
        stack.Arg3().NumericByRef().s4));

    NANOCLR_NOCLEANUP_NOLABEL();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeIpc::NowNanoseconds___STATIC__I8(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    stack.SetResult_I8((CLR_INT64)QnxIpc::NowNs());

    NANOCLR_NOCLEANUP_NOLABEL();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeIpc::GetStats___STATIC__VOID__SZARRAY_I8(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    CLR_RT_HeapBlock_Array *values = Array(stack.Arg0(), DATATYPE_I8, 0);
    if (values == nullptr)
    {
        NANOCLR_SET_AND_LEAVE(CLR_E_INVALID_PARAMETER);
    }

    QnxIpc::GetStats((int64_t *)values->GetFirstElement(), (int)values->m_numOfElements);

    NANOCLR_NOCLEANUP();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeIpc::TestPost___STATIC__I4__I4__I4__I4__I4(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    stack.SetResult_I4(QnxIpc::TestPost(
        stack.Arg0().NumericByRef().s4,
        stack.Arg1().NumericByRef().s4,
        stack.Arg2().NumericByRef().s4,
        stack.Arg3().NumericByRef().s4));

    NANOCLR_NOCLEANUP_NOLABEL();
}
