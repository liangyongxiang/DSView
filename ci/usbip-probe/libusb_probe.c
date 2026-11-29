#include <libusb-1.0/libusb.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#endif

static void print_result(const char *operation, int result) {
    printf("%s: result=%d name=%s\n", operation, result, libusb_error_name(result));
    fflush(stdout);
}

int main(int argc, char **argv) {
    libusb_context *context = NULL;
    libusb_device **devices = NULL;
    libusb_device_handle *handle = NULL;
    struct libusb_device_descriptor descriptor;
    unsigned char outgoing[64];
    unsigned char incoming[512];
    ssize_t count;
    int transferred = 0;
    int result;
#ifndef _WIN32
    int system_device = -1;
    const char *system_device_path = NULL;

    if (argc == 3 && strcmp(argv[1], "--sys-device") == 0) {
        system_device_path = argv[2];
        result = libusb_set_option(NULL, LIBUSB_OPTION_NO_DEVICE_DISCOVERY);
        print_result("libusb_set_option(NO_DEVICE_DISCOVERY)", result);
        if (result < 0) {
            return 1;
        }
        system_device = open(system_device_path, O_RDWR);
        printf("open(%s): fd=%d errno=%d message=%s\n", system_device_path, system_device,
               system_device < 0 ? errno : 0, system_device < 0 ? strerror(errno) : "success");
        if (system_device < 0) {
            return 1;
        }
    } else if (argc != 1) {
        fprintf(stderr, "usage: %s [--sys-device /dev/bus/usb/BBB/DDD]\n", argv[0]);
        return 2;
    }
#else
    if (argc != 1) {
        fprintf(stderr, "usage: %s\n", argv[0]);
        return 2;
    }
#endif

    result = libusb_init(&context);

    print_result("libusb_init", result);
    if (result < 0) {
#ifndef _WIN32
        if (system_device >= 0) close(system_device);
#endif
        return 1;
    }
    result = libusb_set_option(context, LIBUSB_OPTION_LOG_LEVEL, LIBUSB_LOG_LEVEL_DEBUG);
    print_result("libusb_set_option(LOG_LEVEL=DEBUG)", result);
#ifndef _WIN32
    if (system_device >= 0) {
        result = libusb_wrap_sys_device(context, (intptr_t)system_device, &handle);
        print_result("libusb_wrap_sys_device", result);
        if (result < 0) {
            goto done;
        }
        result = libusb_get_device_descriptor(libusb_get_device(handle), &descriptor);
        print_result("libusb_get_device_descriptor(wrapped)", result);
        if (result < 0) {
            goto done;
        }
        printf("wrapped device vid=%04x pid=%04x\n", descriptor.idVendor, descriptor.idProduct);
        if (descriptor.idVendor != 0x1209 || descriptor.idProduct != 0x0001) {
            result = LIBUSB_ERROR_NO_DEVICE;
            goto done;
        }
        goto opened;
    }
#endif
    count = libusb_get_device_list(context, &devices);
    printf("libusb_get_device_list: count=%zd\n", count);
    if (count < 0) {
        print_result("libusb_get_device_list", (int)count);
        libusb_exit(context);
        return 1;
    }
    for (ssize_t i = 0; i < count; ++i) {
        int descriptor_result = libusb_get_device_descriptor(devices[i], &descriptor);
        if (descriptor_result < 0) {
            printf("device index=%zd bus=%u address=%u descriptor=%d name=%s\n", i,
                   libusb_get_bus_number(devices[i]), libusb_get_device_address(devices[i]),
                   descriptor_result, libusb_error_name(descriptor_result));
            continue;
        }
        printf("device index=%zd bus=%u address=%u vid=%04x pid=%04x\n", i,
               libusb_get_bus_number(devices[i]), libusb_get_device_address(devices[i]),
               descriptor.idVendor, descriptor.idProduct);
        if (descriptor.idVendor == 0x1209 && descriptor.idProduct == 0x0001 && !handle) {
            result = libusb_open(devices[i], &handle);
            print_result("libusb_open(1209:0001)", result);
        }
    }
    if (!handle) {
        fprintf(stderr, "probe device 1209:0001 was not opened\n");
        result = LIBUSB_ERROR_NO_DEVICE;
        goto done;
    }
#ifndef _WIN32
opened:
#endif
    result = libusb_claim_interface(handle, 0);
    print_result("libusb_claim_interface(0)", result);
    if (result < 0) {
        goto done;
    }
    for (size_t i = 0; i < sizeof(outgoing); ++i) {
        outgoing[i] = (unsigned char)i;
    }
    result = libusb_bulk_transfer(handle, 0x01, outgoing, sizeof(outgoing), &transferred, 5000);
    printf("libusb_bulk_transfer(OUT 0x01): result=%d name=%s transferred=%d\n",
           result, libusb_error_name(result), transferred);
    if (result < 0 || transferred != (int)sizeof(outgoing)) {
        if (result == 0) result = LIBUSB_ERROR_IO;
        goto release;
    }
    transferred = 0;
    result = libusb_bulk_transfer(handle, 0x81, incoming, sizeof(incoming), &transferred, 5000);
    printf("libusb_bulk_transfer(IN 0x81): result=%d name=%s transferred=%d\n",
           result, libusb_error_name(result), transferred);
    if (result < 0 || transferred != (int)sizeof(incoming)) {
        if (result == 0) result = LIBUSB_ERROR_IO;
        goto release;
    }
    for (size_t i = 0; i < sizeof(incoming); ++i) {
        if (incoming[i] != (unsigned char)i) {
            fprintf(stderr, "bulk IN mismatch at %zu: got=%u expected=%u\n", i, incoming[i], (unsigned char)i);
            result = LIBUSB_ERROR_IO;
            goto release;
        }
    }
    printf("probe passed: opened 1209:0001, claimed interface 0, bulk OUT 64, bulk IN 512\n");
    result = 0;

release:
    {
        int release_result = libusb_release_interface(handle, 0);
        print_result("libusb_release_interface(0)", release_result);
    }
done:
    if (handle) {
        libusb_close(handle);
    }
    if (devices) {
        libusb_free_device_list(devices, 1);
    }
    libusb_exit(context);
#ifndef _WIN32
    if (system_device >= 0) close(system_device);
#endif
    return result < 0 ? 1 : result;
}
