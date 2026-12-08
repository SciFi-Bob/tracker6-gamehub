/*
 * t6cam.sys: a minimal function driver for the Tobii Tracker 6 camera
 * interface (USB\VID_2104&PID_0410&MI_00) under Wine.
 *
 * On Windows the camera's driver registers its kernel-streaming device
 * interfaces, and Tobii Game Hub finds the camera through them. Wine has no
 * camera driver for it, so this driver does that one job: when the device
 * starts it enables the interfaces (t6cam.inf declares them, with their
 * Device Parameters), and disables them when the device goes away. The
 * instance ID, and so the interface paths, follow the camera to any USB port.
 * Every IRP is passed down to the USB device unchanged.
 */

#include <ntddk.h>
#include <initguid.h>

DEFINE_GUID(T6_KSCATEGORY_VIDEO,         0x6994ad05, 0x93ef, 0x11d0, 0xa3, 0xcc, 0x00, 0xa0, 0xc9, 0x22, 0x31, 0x96);
DEFINE_GUID(T6_KSCATEGORY_CAPTURE,       0x65e8773d, 0x8f56, 0x11d0, 0xa3, 0xb9, 0x00, 0xa0, 0xc9, 0x22, 0x31, 0x96);
DEFINE_GUID(T6_KSCATEGORY_VIDEO_CAMERA,  0xe5323777, 0xf976, 0x4f5b, 0x9b, 0x55, 0xb9, 0x46, 0x99, 0xc4, 0x6e, 0x44);
DEFINE_GUID(T6_KSCATEGORY_SENSOR_CAMERA, 0x24e552d7, 0x6523, 0x47f7, 0xa6, 0x47, 0xd3, 0x46, 0x5b, 0xf1, 0xf5, 0xca);

static const GUID *const categories[] =
{
    &T6_KSCATEGORY_VIDEO, &T6_KSCATEGORY_CAPTURE, &T6_KSCATEGORY_VIDEO_CAMERA, &T6_KSCATEGORY_SENSOR_CAMERA,
};
#define NB_CATEGORIES (sizeof(categories) / sizeof(categories[0]))

struct t6cam
{
    DEVICE_OBJECT *lower;
    DEVICE_OBJECT *pdo;
    UNICODE_STRING links[NB_CATEGORIES];
    BOOLEAN enabled;
};

static void set_interfaces(DEVICE_OBJECT *fdo, BOOLEAN enable)
{
    struct t6cam *cam = fdo->DeviceExtension;
    unsigned int i;
    NTSTATUS status;

    if (cam->enabled == enable) return;
    for (i = 0; i < NB_CATEGORIES; i++)
    {
        if (enable && !cam->links[i].Buffer)
        {
            status = IoRegisterDeviceInterface(cam->pdo, categories[i], NULL, &cam->links[i]);
            if (!NT_SUCCESS(status))
            {
                DbgPrint("t6cam: IoRegisterDeviceInterface failed %#x\n", (unsigned int)status);
                continue;
            }
        }
        if (cam->links[i].Buffer)
        {
            status = IoSetDeviceInterfaceState(&cam->links[i], enable);
            DbgPrint("t6cam: %s %.*ws: %#x\n", enable ? "enable" : "disable",
                     (int)(cam->links[i].Length / sizeof(WCHAR)), cam->links[i].Buffer, (unsigned int)status);
        }
    }
    cam->enabled = enable;
}

static NTSTATUS WINAPI pass_down(DEVICE_OBJECT *fdo, IRP *irp)
{
    struct t6cam *cam = fdo->DeviceExtension;
    IoSkipCurrentIrpStackLocation(irp);
    return IoCallDriver(cam->lower, irp);
}

static NTSTATUS WINAPI dispatch_pnp(DEVICE_OBJECT *fdo, IRP *irp)
{
    struct t6cam *cam = fdo->DeviceExtension;
    IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
    DEVICE_OBJECT *lower = cam->lower;
    unsigned int i;
    NTSTATUS status;

    switch (stack->MinorFunction)
    {
    case IRP_MN_START_DEVICE:
        set_interfaces(fdo, TRUE);
        break;
    case IRP_MN_SURPRISE_REMOVAL:
        set_interfaces(fdo, FALSE);
        break;
    case IRP_MN_REMOVE_DEVICE:
        set_interfaces(fdo, FALSE);
        IoSkipCurrentIrpStackLocation(irp);
        status = IoCallDriver(lower, irp);
        for (i = 0; i < NB_CATEGORIES; i++) RtlFreeUnicodeString(&cam->links[i]);
        IoDetachDevice(lower);
        IoDeleteDevice(fdo);
        return status;
    }
    return pass_down(fdo, irp);
}

static NTSTATUS WINAPI add_device(DRIVER_OBJECT *driver, DEVICE_OBJECT *pdo)
{
    DEVICE_OBJECT *fdo;
    struct t6cam *cam;
    NTSTATUS status;

    if ((status = IoCreateDevice(driver, sizeof(*cam), NULL, FILE_DEVICE_UNKNOWN, 0, FALSE, &fdo)))
        return status;
    cam = fdo->DeviceExtension;
    RtlZeroMemory(cam, sizeof(*cam));
    if (!(cam->lower = IoAttachDeviceToDeviceStack(fdo, pdo)))
    {
        IoDeleteDevice(fdo);
        return STATUS_NO_SUCH_DEVICE;
    }
    cam->pdo = pdo;
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    DbgPrint("t6cam: attached to %p\n", pdo);
    return STATUS_SUCCESS;
}

static void WINAPI driver_unload(DRIVER_OBJECT *driver)
{
}

NTSTATUS WINAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
    unsigned int i;

    for (i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) driver->MajorFunction[i] = pass_down;
    driver->MajorFunction[IRP_MJ_PNP] = dispatch_pnp;
    driver->DriverExtension->AddDevice = add_device;
    driver->DriverUnload = driver_unload;
    return STATUS_SUCCESS;
}
