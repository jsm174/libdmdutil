#include <libusb-1.0/libusb.h>

#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#if defined(_WIN32) || defined(_WIN64)
#include <setupapi.h>
#include <windows.h>
#endif

#include "DMDUtil/DMDUtil.h"
#include "devices/PinDMD2.h"
#include "libserialport.h"

namespace
{

uint16_t targetVendorId = 0x0314;
uint16_t targetProductId = 0xe457;
bool writeFrames = false;
bool writeSerial = false;

#if defined(_WIN32) || defined(_WIN64)
std::string ToUpper(const char* pText)
{
  std::string text(pText);
  for (char& c : text) c = (char)toupper((unsigned char)c);
  return text;
}

void PrintProperty(HDEVINFO info, SP_DEVINFO_DATA* pData, DWORD property, const char* pLabel)
{
  char buffer[2048] = {0};
  DWORD type = 0;
  if (!SetupDiGetDeviceRegistryPropertyA(info, pData, property, &type, (PBYTE)buffer, sizeof(buffer) - 2, nullptr))
  {
    printf("  %-16s (none)\n", pLabel);
    return;
  }

  if (type == REG_MULTI_SZ)
  {
    for (const char* pEntry = buffer; *pEntry; pEntry += strlen(pEntry) + 1) printf("  %-16s %s\n", pLabel, pEntry);
    return;
  }

  printf("  %-16s %s\n", pLabel, buffer);
}

void PrintLibrary(const char* pName)
{
  char path[MAX_PATH] = {0};
  GetSystemDirectoryA(path, sizeof(path) - 1);
  std::string fullPath = std::string(path) + "\\" + pName;

  if (GetFileAttributesA(fullPath.c_str()) == INVALID_FILE_ATTRIBUTES)
  {
    printf("  %-16s not present (%s)\n", pName, fullPath.c_str());
    return;
  }

  HMODULE hModule = LoadLibraryA(fullPath.c_str());
  if (!hModule)
  {
    printf("  %-16s present but failed to load, error %lu (%s)\n", pName, GetLastError(), fullPath.c_str());
    return;
  }

  printf("  %-16s present and loadable (%s)\n", pName, fullPath.c_str());
  FreeLibrary(hModule);
}

void PrintWindowsDrivers()
{
  char match[64];
  snprintf(match, sizeof(match), "VID_%04X&PID_%04X", targetVendorId, targetProductId);

  printf("\n=== Windows driver binding for %s ===\n", match);

  HDEVINFO info = SetupDiGetClassDevsA(nullptr, nullptr, nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
  if (info == INVALID_HANDLE_VALUE)
  {
    printf("SetupDiGetClassDevs failed, error %lu\n", GetLastError());
    return;
  }

  int found = 0;
  SP_DEVINFO_DATA data;
  data.cbSize = sizeof(data);
  for (DWORD i = 0; SetupDiEnumDeviceInfo(info, i, &data); i++)
  {
    char instanceId[1024] = {0};
    if (!SetupDiGetDeviceInstanceIdA(info, &data, instanceId, sizeof(instanceId) - 1, nullptr)) continue;
    if (ToUpper(instanceId).find(match) == std::string::npos) continue;

    found++;
    printf("Device %d\n", found);
    printf("  %-16s %s\n", "Instance:", instanceId);
    PrintProperty(info, &data, SPDRP_DEVICEDESC, "Description:");
    PrintProperty(info, &data, SPDRP_MFG, "Manufacturer:");
    PrintProperty(info, &data, SPDRP_CLASS, "Class:");
    PrintProperty(info, &data, SPDRP_SERVICE, "Driver service:");
    PrintProperty(info, &data, SPDRP_UPPERFILTERS, "Upper filters:");
    PrintProperty(info, &data, SPDRP_LOWERFILTERS, "Lower filters:");
    PrintProperty(info, &data, SPDRP_HARDWAREID, "Hardware ID:");
  }

  SetupDiDestroyDeviceInfoList(info);

  if (!found) printf("No present device matches %s\n", match);

  printf("\n=== System libraries ===\n");
  PrintLibrary("winusb.dll");
  PrintLibrary("libusbK.dll");
  PrintLibrary("libusb0.dll");
}
#endif

void PrintString(libusb_device_handle* pHandle, uint8_t index, const char* pLabel)
{
  if (index == 0)
  {
    printf("  %-16s (no descriptor)\n", pLabel);
    return;
  }

  char text[256] = {0};
  const int result = libusb_get_string_descriptor_ascii(pHandle, index, (unsigned char*)text, sizeof(text) - 1);
  if (result < 0)
    printf("  %-16s failed: %s\n", pLabel, libusb_error_name(result));
  else
    printf("  %-16s \"%s\"\n", pLabel, text);
}

void PrintEndpoints(libusb_device* pDevice)
{
  libusb_config_descriptor* pConfig = nullptr;
  int result = libusb_get_active_config_descriptor(pDevice, &pConfig);
  if (result != LIBUSB_SUCCESS) result = libusb_get_config_descriptor(pDevice, 0, &pConfig);
  if (result != LIBUSB_SUCCESS)
  {
    printf("  %-16s failed: %s\n", "Config:", libusb_error_name(result));
    return;
  }

  printf("  %-16s value=%d, interfaces=%d\n", "Config:", pConfig->bConfigurationValue, pConfig->bNumInterfaces);
  for (int i = 0; i < pConfig->bNumInterfaces; i++)
  {
    for (int j = 0; j < pConfig->interface[i].num_altsetting; j++)
    {
      const libusb_interface_descriptor* pInterface = &pConfig->interface[i].altsetting[j];
      printf("  %-16s number=%d, alt=%d, class=0x%02x, endpoints=%d\n", "Interface:", pInterface->bInterfaceNumber,
             pInterface->bAlternateSetting, pInterface->bInterfaceClass, pInterface->bNumEndpoints);
      for (int k = 0; k < pInterface->bNumEndpoints; k++)
      {
        const libusb_endpoint_descriptor* pEndpoint = &pInterface->endpoint[k];
        printf("  %-16s address=0x%02x, attributes=0x%02x, max packet=%d\n", "Endpoint:", pEndpoint->bEndpointAddress,
               pEndpoint->bmAttributes, pEndpoint->wMaxPacketSize);
      }
    }
  }

  libusb_free_config_descriptor(pConfig);
}

void PrintRawConfig(libusb_device_handle* pHandle)
{
  uint8_t data[512];
  const int length = libusb_get_descriptor(pHandle, LIBUSB_DT_CONFIG, 0, data, sizeof(data));
  if (length < 0)
  {
    printf("  %-16s failed: %s\n", "Raw config:", libusb_error_name(length));
    return;
  }

  printf("  %-16s %d bytes", "Raw config:", length);
  for (int i = 0; i < length; i++) printf("%s%02x", (i % 16) == 0 ? "\n    " : " ", data[i]);
  printf("\n");
}

void WriteFrame(libusb_device_handle* pHandle, uint8_t value, const char* pLabel)
{
  uint8_t frame[PINDMD2_HEADER_SIZE + PINDMD2_PLANES * PINDMD2_PLANE_SIZE];
  frame[0] = 0x81;
  frame[1] = 0xc3;
  frame[2] = 0xe7;
  frame[3] = 0x00;
  memset(frame + PINDMD2_HEADER_SIZE, value, sizeof(frame) - PINDMD2_HEADER_SIZE);

  int transferred = 0;
  const int result =
      libusb_bulk_transfer(pHandle, PINDMD2_ENDPOINT_OUT, frame, (int)sizeof(frame), &transferred, PINDMD2_TIMEOUT);
  printf("  %-16s %s, sent %d of %d bytes\n", pLabel, libusb_error_name(result), transferred, (int)sizeof(frame));
}

int OpenDevice(libusb_device* pDevice, const libusb_device_descriptor& descriptor)
{
  printf("\n--- Opening %04x:%04x (bus %d, address %d) ---\n", descriptor.idVendor, descriptor.idProduct,
         libusb_get_bus_number(pDevice), libusb_get_device_address(pDevice));
  printf("  %-16s bcdUSB=0x%04x, bcdDevice=0x%04x, class=0x%02x, configurations=%d\n", "Descriptor:", descriptor.bcdUSB,
         descriptor.bcdDevice, descriptor.bDeviceClass, descriptor.bNumConfigurations);

  PrintEndpoints(pDevice);

  libusb_device_handle* pHandle = nullptr;
  int result = libusb_open(pDevice, &pHandle);
  printf("  %-16s %s\n", "libusb_open:", libusb_error_name(result));
  if (result != LIBUSB_SUCCESS) return result;

  PrintString(pHandle, descriptor.iManufacturer, "Manufacturer:");
  PrintString(pHandle, descriptor.iProduct, "Product:");
  PrintString(pHandle, descriptor.iSerialNumber, "Serial:");

  int configuration = 0;
  result = libusb_get_configuration(pHandle, &configuration);
  if (result == LIBUSB_SUCCESS)
    printf("  %-16s %d\n", "Configuration:", configuration);
  else
    printf("  %-16s failed: %s\n", "Configuration:", libusb_error_name(result));

  PrintRawConfig(pHandle);

  result = libusb_claim_interface(pHandle, 0);
  printf("  %-16s %s\n", "Claim interface:", libusb_error_name(result));

  if (writeFrames)
  {
    WriteFrame(pHandle, 0xff, "Write lit frame:");
    std::this_thread::sleep_for(std::chrono::seconds(3));
    WriteFrame(pHandle, 0x00, "Write blank:");
  }

  if (result == LIBUSB_SUCCESS) libusb_release_interface(pHandle, 0);

  libusb_close(pHandle);
  return result;
}

void WriteSerialFrame(sp_port* pPort, uint8_t value, const char* pLabel)
{
  uint8_t frame[PINDMD2_HEADER_SIZE + PINDMD2_PLANES * PINDMD2_PLANE_SIZE];
  frame[0] = 0x81;
  frame[1] = 0xc3;
  frame[2] = 0xe7;
  frame[3] = 0x00;
  memset(frame + PINDMD2_HEADER_SIZE, value, sizeof(frame) - PINDMD2_HEADER_SIZE);

  const int result = (int)sp_blocking_write(pPort, frame, sizeof(frame), PINDMD2_TIMEOUT);
  if (result < 0)
  {
    char* pMessage = sp_last_error_message();
    printf("  %-16s failed: %s\n", pLabel, pMessage ? pMessage : "unknown error");
    if (pMessage) sp_free_error_message(pMessage);
    return;
  }

  sp_drain(pPort);
  printf("  %-16s sent %d of %d bytes\n", pLabel, result, (int)sizeof(frame));
}

void TestSerialPorts()
{
  printf("\n=== Serial ports ===\n");

  sp_port** ppPorts = nullptr;
  if (sp_list_ports(&ppPorts) != SP_OK || !ppPorts)
  {
    printf("Unable to list serial ports\n");
    return;
  }

  int matches = 0;
  for (int i = 0; ppPorts[i]; i++)
  {
    sp_port* pPort = ppPorts[i];
    int vendorId = 0;
    int productId = 0;
    const bool usb = sp_get_port_usb_vid_pid(pPort, &vendorId, &productId) == SP_OK;
    const char* pDescription = sp_get_port_description(pPort);
    const bool match = usb && vendorId == targetVendorId && productId == targetProductId;

    if (usb)
      printf("%s  %04x:%04x  %s%s\n", sp_get_port_name(pPort), vendorId, productId, pDescription ? pDescription : "",
             match ? "  <-- target" : "");
    else
      printf("%s  (not USB)  %s\n", sp_get_port_name(pPort), pDescription ? pDescription : "");

    if (!match) continue;
    matches++;

    const sp_return result = sp_open(pPort, SP_MODE_READ_WRITE);
    if (result != SP_OK)
    {
      char* pMessage = sp_last_error_message();
      printf("  %-16s failed: %s\n", "Open:", pMessage ? pMessage : "unknown error");
      if (pMessage) sp_free_error_message(pMessage);
      continue;
    }

    printf("  %-16s ok\n", "Open:");
    sp_set_baudrate(pPort, 115200);
    sp_set_bits(pPort, 8);
    sp_set_parity(pPort, SP_PARITY_NONE);
    sp_set_stopbits(pPort, 1);
    sp_set_flowcontrol(pPort, SP_FLOWCONTROL_NONE);
    sp_set_dtr(pPort, SP_DTR_ON);
    sp_set_rts(pPort, SP_RTS_ON);

    WriteSerialFrame(pPort, 0xff, "Write lit frame:");
    std::this_thread::sleep_for(std::chrono::seconds(3));
    WriteSerialFrame(pPort, 0x00, "Write blank:");

    sp_close(pPort);
  }

  sp_free_port_list(ppPorts);

  if (!matches) printf("No serial port matches %04x:%04x\n", targetVendorId, targetProductId);
}

}  // namespace

int main(int argc, char* argv[])
{
  setvbuf(stdout, nullptr, _IONBF, 0);
  setvbuf(stderr, nullptr, _IONBF, 0);

  if (argc == 2 && strcmp(argv[1], "--write") == 0)
  {
    writeFrames = true;
  }
  else if (argc == 2 && strcmp(argv[1], "--serial") == 0)
  {
    writeSerial = true;
  }
  else if (argc == 3)
  {
    targetVendorId = (uint16_t)strtoul(argv[1], nullptr, 16);
    targetProductId = (uint16_t)strtoul(argv[2], nullptr, 16);
  }
  else if (argc != 1)
  {
    printf("Usage: %s [--write | --serial | vendor-id-hex product-id-hex]\n", argv[0]);
    return 2;
  }

  const libusb_version* pVersion = libusb_get_version();
  printf("dmdutil-usb-info, libdmdutil %s\n", DMDUTIL_VERSION);
  printf("libusb %d.%d.%d.%d%s (%s)\n", pVersion->major, pVersion->minor, pVersion->micro, pVersion->nano, pVersion->rc,
         pVersion->describe);
  printf("Process is %d-bit\n", (int)(sizeof(void*) * 8));
  printf("Target device %04x:%04x\n", targetVendorId, targetProductId);

#if defined(_WIN32) || defined(_WIN64)
  PrintWindowsDrivers();
#endif

  if (writeSerial) TestSerialPorts();

  printf("\n=== libusb debug log ===\n");

  libusb_set_option(nullptr, LIBUSB_OPTION_LOG_LEVEL, LIBUSB_LOG_LEVEL_DEBUG);

  libusb_context* pContext = nullptr;
  int result = libusb_init(&pContext);
  if (result != LIBUSB_SUCCESS)
  {
    printf("Unable to initialize libusb: %s\n", libusb_error_name(result));
    return 1;
  }

  libusb_set_option(pContext, LIBUSB_OPTION_LOG_LEVEL, LIBUSB_LOG_LEVEL_DEBUG);

  libusb_device** ppDevices = nullptr;
  const ssize_t count = libusb_get_device_list(pContext, &ppDevices);

  printf("\n=== USB devices seen by libusb: %d ===\n", (int)count);

  int matches = 0;
  int opened = 0;
  int lastResult = LIBUSB_SUCCESS;

  for (ssize_t i = 0; i < count; i++)
  {
    libusb_device_descriptor descriptor;
    if (libusb_get_device_descriptor(ppDevices[i], &descriptor) != LIBUSB_SUCCESS) continue;

    const bool match = descriptor.idVendor == targetVendorId && descriptor.idProduct == targetProductId;
    printf("%04x:%04x bus %d address %d%s\n", descriptor.idVendor, descriptor.idProduct,
           libusb_get_bus_number(ppDevices[i]), libusb_get_device_address(ppDevices[i]), match ? "  <-- target" : "");
  }

  for (ssize_t i = 0; i < count; i++)
  {
    libusb_device_descriptor descriptor;
    if (libusb_get_device_descriptor(ppDevices[i], &descriptor) != LIBUSB_SUCCESS) continue;
    if (descriptor.idVendor != targetVendorId || descriptor.idProduct != targetProductId) continue;

    matches++;
    lastResult = OpenDevice(ppDevices[i], descriptor);
    if (lastResult == LIBUSB_SUCCESS) opened++;
  }

  if (ppDevices) libusb_free_device_list(ppDevices, 1);
  libusb_exit(pContext);

  printf("\n=== Summary ===\n");
  printf("Matching devices: %d\n", matches);
  printf("Opened and claimed: %d\n", opened);
  if (matches > 0 && opened == 0) printf("Last error: %s\n", libusb_error_name(lastResult));

  return (matches > 0 && opened == matches) ? 0 : 1;
}
