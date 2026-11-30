//
// Copyright (c) .NET Foundation and Contributors
// See LICENSE file in the project root for full license information.
//

// QFlat.Qnx.NativeDevices natives: I2C over devctl(DCMD_I2C_*) (<hw/i2c.h>), and GPIO over libgpio (<hw/gpio_api.h>),
// loaded with dlopen on first use so nanoCLR runs on targets without it. Both are short messages to a driver process
// and run inline on the CLR thread. Results are 0 or an errno; descriptors and levels come back as themselves, errors
// as -errno.

#include "QFlat_Qnx.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <hw/gpio_api.h>
#include <hw/i2c.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

namespace
{
    // A byte array argument with at least minimum elements, or nullptr (also for a null array when minimum is 0).
    CLR_RT_HeapBlock_Array *Bytes(CLR_RT_HeapBlock &argument, CLR_INT32 minimum)
    {
        CLR_RT_HeapBlock_Array *array = argument.DereferenceArray();
        if (array == nullptr || array->m_typeOfElement != DATATYPE_U1 || array->m_numOfElements < (CLR_UINT32)minimum)
        {
            return nullptr;
        }

        return array;
    }

    int Open(const char *path)
    {
        if (path == nullptr)
        {
            return -EINVAL;
        }

        int fd = open(path, O_RDWR | O_CLOEXEC);
        return fd < 0 ? -errno : fd;
    }

    // One I2C transaction: send, receive, or send then a repeated-start receive (DCMD_I2C_SENDRECV).
    int I2cTransfer(int fd, unsigned address, const CLR_UINT8 *write, unsigned writeLength, CLR_UINT8 *read,
                    unsigned readLength)
    {
        if (writeLength > MAX_I2C_DATA_LEN || readLength > MAX_I2C_DATA_LEN || (writeLength == 0 && readLength == 0))
        {
            return EINVAL;
        }

        // The header, then the data: what is sent on the way in, what was received on the way out.
        static_assert(sizeof(i2c_send_t) == sizeof(i2c_recv_t), "one header size for a send or a receive");
        const size_t header = writeLength != 0 && readLength != 0 ? sizeof(i2c_sendrecv_t) : sizeof(i2c_send_t);
        const size_t data = writeLength > readLength ? writeLength : readLength;
        alignas(8) unsigned char local[256];
        unsigned char *message = header + data <= sizeof local ? local : (unsigned char *)malloc(header + data);
        if (message == nullptr)
        {
            return ENOMEM;
        }

        memset(message, 0, header + data);
        int command;
        if (writeLength != 0 && readLength != 0)
        {
            i2c_sendrecv_t *m = (i2c_sendrecv_t *)message;
            m->slave.addr = address;
            m->slave.fmt = I2C_ADDRFMT_7BIT;
            m->send_len = writeLength;
            m->recv_len = readLength;
            m->stop = 1;
            command = DCMD_I2C_SENDRECV;
        }
        else if (writeLength != 0)
        {
            i2c_send_t *m = (i2c_send_t *)message;
            m->slave.addr = address;
            m->slave.fmt = I2C_ADDRFMT_7BIT;
            m->len = writeLength;
            m->stop = 1;
            command = DCMD_I2C_SEND;
        }
        else
        {
            i2c_recv_t *m = (i2c_recv_t *)message;
            m->slave.addr = address;
            m->slave.fmt = I2C_ADDRFMT_7BIT;
            m->len = readLength;
            m->stop = 1;
            command = DCMD_I2C_RECV;
        }

        if (writeLength != 0)
        {
            memcpy(message + header, write, writeLength);
        }

        int error = devctl(fd, command, message, header + data, nullptr);
        if (error == EOK && readLength != 0)
        {
            memcpy(read, message + header, readLength);
        }

        if (message != local)
        {
            free(message);
        }

        return error;
    }

    // libgpio, bound on first use.
    struct Gpio
    {
        decltype(&gpio_open) open;
        decltype(&gpio_close) close;
        decltype(&gpio_set_dir) setDir;
        decltype(&gpio_get_level) getLevel;
        decltype(&gpio_set_level) setLevel;
        decltype(&gpio_set_pull) setPull;
    };

    // The bound library, or nullptr if libgpio.so.1 or one of its functions is missing. CLR thread only.
    const Gpio *Libgpio()
    {
        static Gpio gpio;
        static int state = 0; // 0: not tried; 1: bound; -1: missing

        if (state == 0)
        {
            void *library = dlopen("libgpio.so.1", RTLD_NOW | RTLD_LOCAL);
            if (library != nullptr)
            {
                gpio.open = (decltype(&gpio_open))dlsym(library, "gpio_open");
                gpio.close = (decltype(&gpio_close))dlsym(library, "gpio_close");
                gpio.setDir = (decltype(&gpio_set_dir))dlsym(library, "gpio_set_dir");
                gpio.getLevel = (decltype(&gpio_get_level))dlsym(library, "gpio_get_level");
                gpio.setLevel = (decltype(&gpio_set_level))dlsym(library, "gpio_set_level");
                gpio.setPull = (decltype(&gpio_set_pull))dlsym(library, "gpio_set_pull");
            }

            state = library != nullptr && gpio.open && gpio.close && gpio.setDir && gpio.getLevel && gpio.setLevel &&
                            gpio.setPull
                        ? 1
                        : -1;
        }

        return state == 1 ? &gpio : nullptr;
    }

    gpio_header_t Header(CLR_INT32 bank, CLR_INT32 pin)
    {
        gpio_header_t header;
        header.bank_id = (uint32_t)bank;
        header.pin_id = (uint32_t)pin;
        return header;
    }

    // 0, or the errno of the libgpio call that returned -1.
    int Check(int32_t result)
    {
        return result == -1 ? (errno != 0 ? errno : EIO) : 0;
    }

    int GpioConfigure(const Gpio &gpio, int fd, gpio_header_t pin, int mode, int level)
    {
        const gpio_level_t value = level != 0 ? GPIO_LEVEL_HIGH : GPIO_LEVEL_LOW;
        switch (mode)
        {
            case GpioPinMode_Input:
            case GpioPinMode_InputPullUp:
            case GpioPinMode_InputPullDown:
            {
                gpio_pull_t pull = GPIO_PULL_NONE;
                if (mode == GpioPinMode_InputPullUp)
                {
                    pull = GPIO_PULL_UP;
                }
                else if (mode == GpioPinMode_InputPullDown)
                {
                    pull = GPIO_PULL_DOWN;
                }

                int error = Check(gpio.setPull(fd, pin, pull));
                return error != 0 ? error : Check(gpio.setDir(fd, pin, GPIO_DIR_IN));
            }

            case GpioPinMode_Output:
            {
                // Latch the level first where the module allows it, so the pin doesn't glitch when it turns output.
                (void)gpio.setLevel(fd, pin, value);
                int error = Check(gpio.setDir(fd, pin, GPIO_DIR_OUT));
                return error != 0 ? error : Check(gpio.setLevel(fd, pin, value));
            }

            default:
                return EINVAL;
        }
    }
} // namespace

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeDevices::I2cOpen___STATIC__I4__STRING(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    stack.SetResult_I4(Open(stack.Arg0().RecoverString()));

    NANOCLR_NOCLEANUP_NOLABEL();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeDevices::I2cClose___STATIC__VOID__I4(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    close(stack.Arg0().NumericByRef().s4);

    NANOCLR_NOCLEANUP_NOLABEL();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeDevices::
    I2cTransfer___STATIC__I4__I4__I4__SZARRAY_U1__I4__SZARRAY_U1__I4(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    const CLR_INT32 address = stack.Arg1().NumericByRef().s4;
    const CLR_INT32 writeLength = stack.Arg3().NumericByRef().s4;
    const CLR_INT32 readLength = stack.Arg5().NumericByRef().s4;
    CLR_RT_HeapBlock_Array *write = writeLength > 0 ? Bytes(stack.Arg2(), writeLength) : nullptr;
    CLR_RT_HeapBlock_Array *read = readLength > 0 ? Bytes(stack.Arg4(), readLength) : nullptr;
    if (address < 0 || address > 0x7F || writeLength < 0 || readLength < 0 || (writeLength > 0 && write == nullptr) ||
        (readLength > 0 && read == nullptr))
    {
        NANOCLR_SET_AND_LEAVE(CLR_E_INVALID_PARAMETER);
    }

    stack.SetResult_I4(I2cTransfer(
        stack.Arg0().NumericByRef().s4,
        (unsigned)address,
        write == nullptr ? nullptr : write->GetFirstElement(),
        (unsigned)writeLength,
        read == nullptr ? nullptr : read->GetFirstElement(),
        (unsigned)readLength));

    NANOCLR_NOCLEANUP();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeDevices::I2cSetBusSpeed___STATIC__I4__I4__I4(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    unsigned speed = (unsigned)stack.Arg1().NumericByRef().s4;
    stack.SetResult_I4(devctl(stack.Arg0().NumericByRef().s4, DCMD_I2C_SET_BUS_SPEED, &speed, sizeof speed, nullptr));

    NANOCLR_NOCLEANUP_NOLABEL();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeDevices::GpioOpen___STATIC__I4__STRING(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    const Gpio *gpio = Libgpio();
    const char *path = stack.Arg0().RecoverString();
    int fd = gpio == nullptr ? -ENOSYS : -EINVAL;
    if (gpio != nullptr && path != nullptr)
    {
        errno = 0;
        fd = gpio->open((char *)path);
        fd = fd < 0 ? -Check(-1) : fd;
    }

    stack.SetResult_I4(fd);

    NANOCLR_NOCLEANUP_NOLABEL();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeDevices::GpioClose___STATIC__VOID__I4(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    const Gpio *gpio = Libgpio();
    if (gpio != nullptr)
    {
        gpio->close(stack.Arg0().NumericByRef().s4);
    }

    NANOCLR_NOCLEANUP_NOLABEL();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeDevices::GpioConfigure___STATIC__I4__I4__I4__I4__I4__I4(
    CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    const Gpio *gpio = Libgpio();
    const CLR_INT32 bank = stack.Arg1().NumericByRef().s4;
    const CLR_INT32 pin = stack.Arg2().NumericByRef().s4;
    int error = gpio == nullptr ? ENOSYS : EINVAL;
    if (gpio != nullptr && bank >= 0 && pin >= 0)
    {
        errno = 0;
        error = GpioConfigure(
            *gpio,
            stack.Arg0().NumericByRef().s4,
            Header(bank, pin),
            stack.Arg3().NumericByRef().s4,
            stack.Arg4().NumericByRef().s4);
    }

    stack.SetResult_I4(error);

    NANOCLR_NOCLEANUP_NOLABEL();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeDevices::GpioRead___STATIC__I4__I4__I4__I4(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    const Gpio *gpio = Libgpio();
    const CLR_INT32 bank = stack.Arg1().NumericByRef().s4;
    const CLR_INT32 pin = stack.Arg2().NumericByRef().s4;
    int result = gpio == nullptr ? -ENOSYS : -EINVAL;
    if (gpio != nullptr && bank >= 0 && pin >= 0)
    {
        errno = 0;
        result = (int)gpio->getLevel(stack.Arg0().NumericByRef().s4, Header(bank, pin));
        if (result == -1)
        {
            result = -Check(-1);
        }
        else if (result == GPIO_LEVEL_HIGH)
        {
            result = 1;
        }
    }

    stack.SetResult_I4(result);

    NANOCLR_NOCLEANUP_NOLABEL();
}

HRESULT Library_QFlat_Qnx_QFlat_Qnx_NativeDevices::GpioWrite___STATIC__I4__I4__I4__I4__I4(CLR_RT_StackFrame &stack)
{
    NANOCLR_HEADER();

    const Gpio *gpio = Libgpio();
    const CLR_INT32 bank = stack.Arg1().NumericByRef().s4;
    const CLR_INT32 pin = stack.Arg2().NumericByRef().s4;
    int error = gpio == nullptr ? ENOSYS : EINVAL;
    if (gpio != nullptr && bank >= 0 && pin >= 0)
    {
        const gpio_level_t level = stack.Arg3().NumericByRef().s4 != 0 ? GPIO_LEVEL_HIGH : GPIO_LEVEL_LOW;
        errno = 0;
        error = Check(gpio->setLevel(stack.Arg0().NumericByRef().s4, Header(bank, pin), level));
    }

    stack.SetResult_I4(error);

    NANOCLR_NOCLEANUP_NOLABEL();
}
