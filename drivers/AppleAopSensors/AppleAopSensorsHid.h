/* SPDX-License-Identifier: MIT */
#ifndef APPLE_AOP_SENSORS_HID_H_
#define APPLE_AOP_SENSORS_HID_H_

#include <stddef.h>
#include <stdint.h>

/*
 * HID Sensor Collection V2 (USAGE_PAGE 0x20, USAGE 0x0001) containing all
 * Apple AOP coprocessor sensors on J813 (T8142 / M5):
 *   Report ID 1: Hinge Angle          (0x00E4, data 0x05E1)
 *   Report ID 2: 3D Accelerometer     (0x0073, data 0x0453..0x0455)
 *   Report ID 3: 3D Gyrometer         (0x0076, data 0x0457..0x0459)
 *   Report ID 4: Device Orientation   (0x008A, data 0x0483 quaternion X,Y,Z,W)
 *   Report ID 5: Ambient Light + CCT  (0x0041, data 0x04D1 + 0x04D2)
 *   Report ID 6: AOP Board Temp       (0x0033, data 0x0434)
 */
#define AOP_HID_REPORT_ID_HINGE     1u
#define AOP_HID_REPORT_ID_ACCEL     2u
#define AOP_HID_REPORT_ID_GYRO      3u
#define AOP_HID_REPORT_ID_ORIENT    4u
#define AOP_HID_REPORT_ID_ALS       5u
#define AOP_HID_REPORT_ID_TEMP      6u
#define AOP_HID_SENSOR_COUNT        6u

#define AOP_HID_STR_CHARS           24u
#define AOP_HID_MAX_DESC_BYTES      4096u

/* 1-based Named Array selectors matching HID Sensor Collection V2 descriptors */
#define AOP_SEL_CONN_INTEGRATED     1u
#define AOP_SEL_REPORT_NO_EVENTS    1u
#define AOP_SEL_REPORT_ALL_EVENTS   2u
#define AOP_SEL_POWER_D0            2u

#define AOP_SEL_STATE_UNDEFINED     1u
#define AOP_SEL_STATE_READY         2u
#define AOP_SEL_STATE_NOT_AVAIL     3u
#define AOP_SEL_STATE_NO_DATA       4u
#define AOP_SEL_STATE_INIT          5u

#define AOP_SEL_EVENT_UNKNOWN       1u
#define AOP_SEL_EVENT_STATE_CHG     2u
#define AOP_SEL_EVENT_PROP_CHG      3u
#define AOP_SEL_EVENT_DATA_UPD      4u
#define AOP_SEL_EVENT_POLL_RESP     5u

#pragma pack(push, 1)

/* Common 16-bit sensitivity/min/max feature report (Hinge, Orient, Temp) */
typedef struct _AOP_HID_FEATURE_16 {
    uint8_t  ReportId;
    uint8_t  ConnectionType;
    uint8_t  ReportingState;
    uint8_t  PowerState;
    uint8_t  SensorStatus;
    uint32_t ReportIntervalMs;
    uint32_t MinReportIntervalMs;
    uint16_t ChangeSensitivity;
    int16_t  Maximum;
    int16_t  Minimum;
    uint16_t FriendlyName[AOP_HID_STR_CHARS];
    uint16_t Manufacturer[AOP_HID_STR_CHARS];
    uint16_t Model[AOP_HID_STR_CHARS];
} AOP_HID_FEATURE_16;

/* Hinge uses unsigned 16-bit max/min (0..36000) */
typedef struct _AOP_HID_FEATURE_U16 {
    uint8_t  ReportId;
    uint8_t  ConnectionType;
    uint8_t  ReportingState;
    uint8_t  PowerState;
    uint8_t  SensorStatus;
    uint32_t ReportIntervalMs;
    uint32_t MinReportIntervalMs;
    uint16_t ChangeSensitivity;
    uint16_t Maximum;
    uint16_t Minimum;
    uint16_t FriendlyName[AOP_HID_STR_CHARS];
    uint16_t Manufacturer[AOP_HID_STR_CHARS];
    uint16_t Model[AOP_HID_STR_CHARS];
} AOP_HID_FEATURE_U16;

/* 32-bit sensitivity/min/max feature report (Accel, Gyro, ALS) */
typedef struct _AOP_HID_FEATURE_32 {
    uint8_t  ReportId;
    uint8_t  ConnectionType;
    uint8_t  ReportingState;
    uint8_t  PowerState;
    uint8_t  SensorStatus;
    uint32_t ReportIntervalMs;
    uint32_t MinReportIntervalMs;
    uint32_t ChangeSensitivity;
    int32_t  Maximum;
    int32_t  Minimum;
    uint16_t FriendlyName[AOP_HID_STR_CHARS];
    uint16_t Manufacturer[AOP_HID_STR_CHARS];
    uint16_t Model[AOP_HID_STR_CHARS];
} AOP_HID_FEATURE_32;

typedef struct _AOP_HID_INPUT_HINGE {
    uint8_t  ReportId;
    uint8_t  SensorState;
    uint8_t  SensorEvent;
    uint16_t AngleCentiDeg; /* 0..36000 (0.01 deg) */
} AOP_HID_INPUT_HINGE;

typedef struct _AOP_HID_INPUT_XYZ32 {
    uint8_t  ReportId;
    uint8_t  SensorState;
    uint8_t  SensorEvent;
    int32_t  X;
    int32_t  Y;
    int32_t  Z;
} AOP_HID_INPUT_XYZ32;

typedef struct _AOP_HID_INPUT_ORIENT {
    uint8_t  ReportId;
    uint8_t  SensorState;
    uint8_t  SensorEvent;
    int16_t  Quat[4]; /* X, Y, Z, W in 1e-4 units */
} AOP_HID_INPUT_ORIENT;

typedef struct _AOP_HID_INPUT_ALS {
    uint8_t  ReportId;
    uint8_t  SensorState;
    uint8_t  SensorEvent;
    uint32_t IlluminanceCentiLux; /* 0.01 lux */
    uint32_t ColorTempCentiK;     /* 0.01 Kelvin */
} AOP_HID_INPUT_ALS;

typedef struct _AOP_HID_INPUT_TEMP {
    uint8_t  ReportId;
    uint8_t  SensorState;
    uint8_t  SensorEvent;
    int16_t  TempCentiC; /* 0.01 deg C */
} AOP_HID_INPUT_TEMP;

#pragma pack(pop)

size_t AppleAopSensorsBuildHidDescriptor(uint8_t *OutBuf, size_t Capacity);
size_t AppleAopSensorsBuildHidDescriptorEx(uint8_t *OutBuf, size_t Capacity, int IncludeMotionSensors);
void   AppleAopSensorsFillUtf16(uint16_t *Dst, size_t DstChars, const char *Ascii);

#endif /* APPLE_AOP_SENSORS_HID_H_ */
