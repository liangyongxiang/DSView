#include <libusb-1.0/libusb.h>
#include <stdint.h>
#include <stdio.h>

int main(void) {
    libusb_context *context = NULL;
    libusb_device **devices = NULL;
    libusb_device_handle *handle = NULL;
    struct libusb_device_descriptor descriptor;
    unsigned char outgoing[64];
    unsigned char incoming[512];
    ssize_t count;
    int transferred = 0;
    int result = libusb_init(&context);

    if (result < 0) {
        fprintf(stderr, "libusb_init: %s\n", libusb_error_name(result));
        return 1;
    }
    count = libusb_get_device_list(context, &devices);
    if (count < 0) {
        fprintf(stderr, "libusb_get_device_list: %s\n", libusb_error_name((int)count));
        libusb_exit(context);
        return 1;
    }
    for (ssize_t i = 0; i < count; ++i) {
        if (libusb_get_device_descriptor(devices[i], &descriptor) == 0) {
            printf("device bus=%u address=%u vid=%04x pid=%04x\n",
                   libusb_get_bus_number(devices[i]), libusb_get_device_address(devices[i]),
                   descriptor.idVendor, descriptor.idProduct);
        }
    }
    handle = libusb_open_device_with_vid_pid(context, 0x1209, 0x0001);
    if (!handle) {
        fprintf(stderr, "probe device 1209:0001 not found or could not be opened\n");
        result = LIBUSB_ERROR_NO_DEVICE;
        goto done;
    }
    result = libusb_claim_interface(handle, 0);
    if (result < 0) {
        fprintf(stderr, "libusb_claim_interface: %s\n", libusb_error_name(result));
        goto done;
    }
    for (size_t i = 0; i < sizeof(outgoing); ++i) {
        outgoing[i] = (unsigned char)i;
    }
    result = libusb_bulk_transfer(handle, 0x01, outgoing, sizeof(outgoing), &transferred, 5000);
    if (result < 0 || transferred != (int)sizeof(outgoing)) {
        fprintf(stderr, "bulk OUT: result=%s transferred=%d\n", libusb_error_name(result), transferred);
        if (result == 0) result = LIBUSB_ERROR_IO;
        goto release;
    }
    transferred = 0;
    result = libusb_bulk_transfer(handle, 0x81, incoming, sizeof(incoming), &transferred, 5000);
    if (result < 0 || transferred != (int)sizeof(incoming)) {
        fprintf(stderr, "bulk IN: result=%s transferred=%d\n", libusb_error_name(result), transferred);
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
    libusb_release_interface(handle, 0);
done:
    if (handle) {
        libusb_close(handle);
    }
    libusb_free_device_list(devices, 1);
    libusb_exit(context);
    return result < 0 ? 1 : result;
}
