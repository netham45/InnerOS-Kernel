#!/usr/bin/env python3
"""vk_hold.py [--hold SECONDS] - a Vulkan application without a compiler or a display: create an instance through the loader (every installed ICD is probed, the Venus ICD
creates a virtio-gpu CONTEXT there), list the physical devices, hold the instance for SECONDS (0 = do not hold), destroy it.  One JSON line on stdout once the devices are known:

    {"fixture":"vk_hold","pid":N,"ok":true,"result":0,"devices":[{"name":"...","type":N,"vendor":"0x...."}],"venus":true,"llvmpipe":true,"hold_s":S}

`ok` false with the (negative) VkResult in `result` when vkCreateInstance fails: exit status 2 (a clean refusal); exit 3 when the loader is not installed; 0 otherwise.
SIGTERM/SIGINT end the hold early, with the instance destroyed.  Used by scripts/core-b9.py capacity: the first two holders take the device's whole context quota
(`lklctl boot --gpu-contexts 2`), a third application must then fail or fall back to llvmpipe without hanging.
"""
import ctypes
import json
import os
import signal
import sys
import time


class InstanceCreateInfo(ctypes.Structure):
    _fields_ = [('sType', ctypes.c_uint32), ('pNext', ctypes.c_void_p), ('flags', ctypes.c_uint32), ('pApplicationInfo', ctypes.c_void_p),
                ('enabledLayerCount', ctypes.c_uint32), ('ppEnabledLayerNames', ctypes.c_void_p),
                ('enabledExtensionCount', ctypes.c_uint32), ('ppEnabledExtensionNames', ctypes.c_void_p)]


STRUCTURE_TYPE_INSTANCE_CREATE_INFO = 1
PROPERTIES_BYTES = 1024         # VkPhysicalDeviceProperties is 824 bytes: apiVersion, driverVersion, vendorID, deviceID, deviceType (u32 each), deviceName[256], ...


def main():
    hold = 0.0
    args = sys.argv[1:]
    while args:
        flag = args.pop(0)
        if flag == '--hold' and args:
            hold = float(args.pop(0))
        else:
            sys.exit('usage: vk_hold.py [--hold SECONDS]')
    try:
        vk = ctypes.CDLL('libvulkan.so.1')
    except OSError as error:
        print(json.dumps(dict(fixture='vk_hold', pid=os.getpid(), ok=False, result=None, error=f'libvulkan.so.1: {error}')), flush=True)
        return 3
    vk.vkCreateInstance.argtypes = [ctypes.POINTER(InstanceCreateInfo), ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)]
    vk.vkCreateInstance.restype = ctypes.c_int32
    vk.vkEnumeratePhysicalDevices.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint32), ctypes.c_void_p]
    vk.vkEnumeratePhysicalDevices.restype = ctypes.c_int32
    vk.vkGetPhysicalDeviceProperties.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
    vk.vkGetPhysicalDeviceProperties.restype = None
    vk.vkDestroyInstance.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
    vk.vkDestroyInstance.restype = None

    info = InstanceCreateInfo(sType=STRUCTURE_TYPE_INSTANCE_CREATE_INFO)
    instance = ctypes.c_void_p()
    result = vk.vkCreateInstance(ctypes.byref(info), None, ctypes.byref(instance))
    if result != 0:
        print(json.dumps(dict(fixture='vk_hold', pid=os.getpid(), ok=False, result=result, devices=[], venus=False, llvmpipe=False)), flush=True)
        return 2
    count = ctypes.c_uint32(0)
    enumerated = vk.vkEnumeratePhysicalDevices(instance, ctypes.byref(count), None)
    devices = []
    if enumerated == 0 and count.value:
        handles = (ctypes.c_void_p * count.value)()
        enumerated = vk.vkEnumeratePhysicalDevices(instance, ctypes.byref(count), handles)
        for handle in handles[:count.value]:
            buffer = ctypes.create_string_buffer(PROPERTIES_BYTES)
            vk.vkGetPhysicalDeviceProperties(handle, buffer)
            raw = buffer.raw
            vendor, device_type = int.from_bytes(raw[8:12], 'little'), int.from_bytes(raw[16:20], 'little')
            name = raw[20:276].split(b'\0', 1)[0].decode('utf-8', 'replace')
            devices.append(dict(name=name, type=device_type, vendor=f'0x{vendor:04x}'))
    names = ' '.join(device['name'] for device in devices)
    print(json.dumps(dict(fixture='vk_hold', pid=os.getpid(), ok=True, result=0, enumerate_result=enumerated, devices=devices, venus='Venus' in names,
                          llvmpipe='llvmpipe' in names, hold_s=hold)), flush=True)

    stop = []
    signal.signal(signal.SIGTERM, lambda *_: stop.append(1))
    signal.signal(signal.SIGINT, lambda *_: stop.append(1))
    end = time.monotonic() + hold
    while not stop and time.monotonic() < end:
        time.sleep(0.2)
    vk.vkDestroyInstance(instance, None)
    return 0


if __name__ == '__main__':
    sys.exit(main())
