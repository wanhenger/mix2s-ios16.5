/* Fixed-width local kernel/userspace ABI. Payload is one complete QMI frame. */
#ifndef HAKIOS_RADIO_PROTOCOL_H
#define HAKIOS_RADIO_PROTOCOL_H
#include <stdint.h>
#include <sys/ioccom.h>
#define HR_VERSION 1u
#define HR_MAX 2048u
#define HR_VOICE 9u
#define HR_WMS 5u
struct hr_record { uint32_t version, service, length, reserved; uint64_t epoch; uint8_t data[HR_MAX]; };
struct hr_info { uint32_t version, services, dropped, reserved; uint64_t epoch; };
#define HR_INFO _IOR('R', 1, struct hr_info)
#endif
