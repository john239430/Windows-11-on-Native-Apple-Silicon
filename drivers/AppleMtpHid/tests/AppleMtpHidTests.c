/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#include "../AppleDockChannel.h"
#include "../AppleKeyboardFn.h"
#include "../AppleMtpBootstrap.h"
#include "../AppleMtpHid.h"
#include "../AppleMtpPrebootHandoff.h"
#include "../AppleMtpProtocol.h"
#include "../AppleMtpStream.h"
#include "../AppleTrackpadHaptics.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void
WriteLe16(uint8_t *Data, uint16_t Value)
{
    Data[0] = (uint8_t)Value;
    Data[1] = (uint8_t)(Value >> 8);
}

static uint32_t
ReadLe32(const uint8_t *Data)
{
    return (uint32_t)Data[0] | ((uint32_t)Data[1] << 8) |
           ((uint32_t)Data[2] << 16) | ((uint32_t)Data[3] << 24);
}

static void
WriteLe32(uint8_t *Data, uint32_t Value)
{
    Data[0] = (uint8_t)Value;
    Data[1] = (uint8_t)(Value >> 8);
    Data[2] = (uint8_t)(Value >> 16);
    Data[3] = (uint8_t)(Value >> 24);
}

static void
RefreshChecksum(uint8_t *Packet, size_t Length)
{
    uint32_t checksum;
    size_t checksumOffset = Length - APPLE_DOCKCHANNEL_PACKET_CHECKSUM_SIZE;

    assert(AppleDockChannelComputeChecksum(Packet, checksumOffset, &checksum) ==
           AppleDockChannelSuccess);
    Packet[checksumOffset] = (uint8_t)checksum;
    Packet[checksumOffset + 1U] = (uint8_t)(checksum >> 8);
    Packet[checksumOffset + 2U] = (uint8_t)(checksum >> 16);
    Packet[checksumOffset + 3U] = (uint8_t)(checksum >> 24);
}

static void
ParsePacketAndMessage(
    const uint8_t *Packet,
    size_t Length,
    APPLE_DOCKCHANNEL_PACKET_VIEW *PacketView,
    APPLE_MTP_MESSAGE_VIEW *MessageView
    )
{
    assert(AppleDockChannelParsePacket(Packet, Length, PacketView) ==
           AppleDockChannelSuccess);
    assert(AppleMtpParseMessage(PacketView, MessageView) == AppleMtpSuccess);
}

static void
TestRegistersAndStatus(void)
{
    uint32_t txBit;
    uint32_t rxBit;
    uint32_t mask;
    uint32_t offset;
    uint8_t bytes[3] = { 0 };
    uint8_t count = 0;
    int txPending;
    int rxPending;

    assert(APPLE_DOCKCHANNEL_DATA_REGION_OFFSET == 0x4000U);
    assert(APPLE_DOCKCHANNEL_DATA_TX32 == 0x10U);
    assert(APPLE_DOCKCHANNEL_DATA_RX32 == 0x28U);
    assert(APPLE_DOCKCHANNEL_DATA_RX_COUNT == 0x2cU);
    assert(AppleDockChannelIrqBits(3, &txBit, &rxBit) ==
           AppleDockChannelSuccess);
    assert(txBit == 0x40U && rxBit == 0x80U);
    assert(AppleDockChannelIrqBits(15, &txBit, &rxBit) ==
           AppleDockChannelSuccess);
    assert(txBit == 0x40000000U && rxBit == 0x80000000U);
    assert(AppleDockChannelIrqBits(16, &txBit, &rxBit) ==
           AppleDockChannelInvalidArgument);

    assert(AppleDockChannelUpdateIrqMask(0xffffU, 3, 0, 1, &mask) ==
           AppleDockChannelSuccess);
    assert((mask & 0x40U) == 0U && (mask & 0x80U) != 0U);
    assert(AppleDockChannelDecodeIrqFlags(mask, 3, &txPending, &rxPending) ==
           AppleDockChannelSuccess);
    assert(!txPending && rxPending);

    assert(AppleDockChannelGetTxRegister(1, &offset) ==
           AppleDockChannelSuccess && offset == 0x04U);
    assert(AppleDockChannelGetTxRegister(4, &offset) ==
           AppleDockChannelSuccess && offset == 0x10U);
    assert(AppleDockChannelGetRxRegister(3, &offset) ==
           AppleDockChannelSuccess && offset == 0x24U);
    assert(AppleDockChannelGetRxRegister(0, &offset) ==
           AppleDockChannelInvalidArgument);

    assert(AppleDockChannelDecodeNarrowRx(
               0x33221107U, 3, bytes, sizeof(bytes), &count) ==
           AppleDockChannelSuccess);
    assert(count == 7U && bytes[0] == 0x11U && bytes[1] == 0x22U &&
           bytes[2] == 0x33U);
    assert(AppleDockChannelDecodeNarrowRx(
               0, 3, bytes, 2, &count) == AppleDockChannelBufferTooSmall);
    assert(AppleDockChannelClampThreshold(64, 100) == 64U);
    assert(AppleDockChannelClampThreshold(64, 12) == 12U);
    assert(AppleDockChannelTransferWidth(4, 9) == 4U);
    assert(AppleDockChannelTransferWidth(3, 9) == 1U);
    assert(AppleDockChannelTransferWidth(0, 9) == 0U);
}

static void
TestDockPacketFraming(void)
{
    static const uint8_t body[8] = { 0x80, 0, 2, 0, 0, 0, 0, 0 };
    uint8_t packet[64];
    APPLE_DOCKCHANNEL_PACKET_VIEW view;
    uint32_t checksum;
    size_t length;
    size_t truncated;

    assert(AppleDockChannelComputeChecksum(body, sizeof(body), &checksum) ==
           AppleDockChannelSuccess);
    assert(checksum == 0xfffdff7fU);
    assert(AppleDockChannelComputeChecksum(body, 7, &checksum) ==
           AppleDockChannelInvalidAlignment);

    assert(AppleDockChannelBuildPacket(
               APPLE_DOCKCHANNEL_CHANNEL_COMMAND, 7, 2, body, sizeof(body),
               packet, sizeof(packet), &length) == AppleDockChannelSuccess);
    assert(length == 20U && packet[0] == 8U && packet[1] == 0x11U &&
           packet[2] == 8U && packet[4] == 7U && packet[5] == 2U);
    assert(AppleDockChannelParsePacket(packet, length, &view) ==
           AppleDockChannelSuccess);
    assert(view.BodyLength == 8U && view.Sequence == 7U &&
           memcmp(view.Body, body, sizeof(body)) == 0);

    for (truncated = 0U; truncated < length; truncated++) {
        assert(AppleDockChannelParsePacket(packet, truncated, &view) !=
               AppleDockChannelSuccess);
    }
    assert(AppleDockChannelParsePacket(packet, length + 1U, &view) ==
           AppleDockChannelTrailingData);
    packet[8] ^= 1U;
    assert(AppleDockChannelParsePacket(packet, length, &view) ==
           AppleDockChannelInvalidChecksum);
    packet[8] ^= 1U;
    packet[0] = 7U;
    assert(AppleDockChannelParsePacket(packet, length, &view) ==
           AppleDockChannelInvalidHeader);
    packet[0] = 8U;
    packet[1] = 0x13U;
    assert(AppleDockChannelParsePacket(packet, length, &view) ==
           AppleDockChannelInvalidChannel);
    packet[1] = 0x11U;
    packet[5] = 16U;
    assert(AppleDockChannelParsePacket(packet, length, &view) ==
           AppleDockChannelInvalidInterface);

    assert(AppleDockChannelBuildPacket(
               0x13U, 0, 0, body, sizeof(body), packet, sizeof(packet),
               &length) == AppleDockChannelInvalidChannel);
    assert(AppleDockChannelBuildPacket(
               0x11U, 0, 0, body, 7, packet, sizeof(packet), &length) ==
           AppleDockChannelInvalidAlignment);
}

static void
TestBoundedStreamReassembly(void)
{
    static const uint8_t body[8] = { 0x80, 0, 2, 0, 0, 0, 0, 0 };
    uint8_t packet[64];
    APPLE_MTP_STREAM stream;
    APPLE_DOCKCHANNEL_PACKET_VIEW view;
    size_t length;
    size_t index;
    int ready = 0;

    AppleMtpStreamReset(&stream);
    assert(AppleDockChannelBuildPacket(
               APPLE_DOCKCHANNEL_CHANNEL_COMMAND, 7, 2, body, sizeof(body),
               packet, sizeof(packet), &length) == AppleDockChannelSuccess);
    for (index = 0U; index < length; index++) {
        assert(AppleMtpStreamPushByte(
                   &stream, packet[index], &view, &ready) ==
               AppleDockChannelSuccess);
        assert(ready == (index + 1U == length));
    }
    assert(view.Sequence == 7U && view.Interface == 2U);
    assert(AppleMtpStreamPushByte(&stream, 0, &view, &ready) ==
           AppleDockChannelTrailingData);
    AppleMtpStreamConsume(&stream);

    packet[2] = 0xfcU;
    packet[3] = 0xffU;
    for (index = 0U; index < APPLE_DOCKCHANNEL_PACKET_HEADER_SIZE; index++) {
        APPLE_DOCKCHANNEL_STATUS status = AppleMtpStreamPushByte(
            &stream, packet[index], &view, &ready);
        if (index + 1U == APPLE_DOCKCHANNEL_PACKET_HEADER_SIZE)
            assert(status == AppleDockChannelInvalidLength);
        else
            assert(status == AppleDockChannelSuccess);
    }
    assert(stream.Length == 0U && stream.ExpectedLength == 0U);
}

static void
TestControlBuildersAndAcks(void)
{
    uint8_t packet[128];
    static const uint8_t setReport[] = { 7, 0x55, 0xaa };
    static const uint8_t ackPayload[] = { 0x10, 0xaa, 0xbb };
    APPLE_DOCKCHANNEL_PACKET_VIEW packetView;
    APPLE_MTP_MESSAGE_VIEW message;
    APPLE_MTP_CONTROL_COMMAND_VIEW command;
    APPLE_MTP_ACK_VIEW ack;
    size_t length;

    assert(AppleMtpBuildEnableInterfacePacket(
               9, 3, packet, sizeof(packet), &length) == AppleMtpSuccess);
    ParsePacketAndMessage(packet, length, &packetView, &message);
    assert(packetView.Channel == 0x11U && packetView.Interface == 0U &&
           packetView.Sequence == 9U);
    assert(message.Flags == 0x80U && message.PayloadLength == 2U &&
           message.Payload[0] == 0xb4U && message.Payload[1] == 3U);
    assert(AppleMtpParseControlCommand(&message, &command) == AppleMtpSuccess);
    assert(command.Kind == AppleMtpControlCommandEnable &&
           command.TargetInterface == 3U);

    /*
     * Power method 2 on the wire.  Apple's setInterfacePowerHasChanged is
     * 40 02 <iface> <state> 01 <status le32>; the four-byte method-1 form this
     * once built is rejected by M5-era firmware with kIOReturnBadArgument
     * before any field is read, so the length and the method byte are the two
     * things worth pinning here.
     */
    assert(AppleMtpBuildResetInterfacePacket(
               10, 3, 2, APPLE_MTP_POWER_METHOD_TRANSACTIONAL,
               APPLE_MTP_POWER_PHASE_HAS_CHANGED, 0U,
               packet, sizeof(packet), &length) == AppleMtpSuccess);
    ParsePacketAndMessage(packet, length, &packetView, &message);
    assert(message.PayloadLength == 9U);
    assert(message.Payload[0] == APPLE_MTP_COMMAND_RESET_INTERFACE &&
           message.Payload[1] == APPLE_MTP_POWER_METHOD_TRANSACTIONAL &&
           message.Payload[2] == 3U && message.Payload[3] == 2U &&
           message.Payload[4] == APPLE_MTP_POWER_PHASE_HAS_CHANGED &&
           message.Payload[5] == 0U && message.Payload[6] == 0U &&
           message.Payload[7] == 0U && message.Payload[8] == 0U);
    assert(AppleMtpParseControlCommand(&message, &command) == AppleMtpSuccess);
    assert(command.Kind == AppleMtpControlCommandReset &&
           command.TargetInterface == 3U && command.ResetState == 2U &&
           command.PowerMethod == APPLE_MTP_POWER_METHOD_TRANSACTIONAL &&
           command.PowerPhase == APPLE_MTP_POWER_PHASE_HAS_CHANGED &&
           command.PowerStatus == 0U);

    assert(AppleMtpBuildResetInterfacePacket(
               10, 3, 0, APPLE_MTP_POWER_METHOD_TRANSACTIONAL,
               APPLE_MTP_POWER_PHASE_WILL_CHANGE, 0U,
               packet, sizeof(packet), &length) == AppleMtpSuccess);
    ParsePacketAndMessage(packet, length, &packetView, &message);
    assert(message.Payload[3] == 0U &&
           message.Payload[4] == APPLE_MTP_POWER_PHASE_WILL_CHANGE);

    /* The status word round-trips little-endian. */
    assert(AppleMtpBuildResetInterfacePacket(
               10, 3, 2, APPLE_MTP_POWER_METHOD_TRANSACTIONAL,
               APPLE_MTP_POWER_PHASE_HAS_CHANGED, 0xdeadbeefU,
               packet, sizeof(packet), &length) == AppleMtpSuccess);
    ParsePacketAndMessage(packet, length, &packetView, &message);
    assert(message.Payload[5] == 0xefU && message.Payload[6] == 0xbeU &&
           message.Payload[7] == 0xadU && message.Payload[8] == 0xdeU);
    assert(AppleMtpParseControlCommand(&message, &command) == AppleMtpSuccess);
    assert(command.PowerStatus == 0xdeadbeefU);

    /* J414s/Asahi direct power transition: exactly 40 01 iface state. */
    assert(AppleMtpBuildResetInterfacePacket(
               10, 3, 2, APPLE_MTP_POWER_METHOD_DIRECT,
               APPLE_MTP_POWER_PHASE_WILL_CHANGE, 0U,
               packet, sizeof(packet), &length) == AppleMtpSuccess);
    ParsePacketAndMessage(packet, length, &packetView, &message);
    assert(message.PayloadLength == 4U &&
           message.Payload[0] == APPLE_MTP_COMMAND_RESET_INTERFACE &&
           message.Payload[1] == APPLE_MTP_POWER_METHOD_DIRECT &&
           message.Payload[2] == 3U && message.Payload[3] == 2U);
    assert(AppleMtpParseControlCommand(&message, &command) == AppleMtpSuccess);
    assert(command.Kind == AppleMtpControlCommandReset &&
           command.PowerMethod == APPLE_MTP_POWER_METHOD_DIRECT &&
           command.PowerPhase == APPLE_MTP_POWER_PHASE_WILL_CHANGE &&
           command.PowerStatus == 0U);

    assert(AppleMtpBuildResetInterfacePacket(
               10, 3, 1, APPLE_MTP_POWER_METHOD_DIRECT,
               APPLE_MTP_POWER_PHASE_WILL_CHANGE, 0U,
               packet, sizeof(packet), &length) ==
           AppleMtpUnsupportedMessage);
    assert(AppleMtpBuildResetInterfacePacket(
               10, 3, 2, APPLE_MTP_POWER_METHOD_TRANSACTIONAL, 2U, 0U,
               packet, sizeof(packet), &length) ==
           AppleMtpUnsupportedMessage);
    assert(AppleMtpBuildResetInterfacePacket(
               10, 3, 2, APPLE_MTP_POWER_METHOD_DIRECT,
               APPLE_MTP_POWER_PHASE_HAS_CHANGED, 0U,
               packet, sizeof(packet), &length) ==
           AppleMtpUnsupportedMessage);

    assert(AppleMtpBuildGetReportPacket(
               11, 4, AppleMtpFeatureReport, 0x10, packet,
               sizeof(packet), &length) == AppleMtpSuccess);
    ParsePacketAndMessage(packet, length, &packetView, &message);
    assert(message.Flags == 0x81U && message.PayloadLength == 1U &&
           message.Payload[0] == 0x10U);
    assert(AppleMtpBuildGetReportPacket(
               11, 4, AppleMtpFeatureReport, 0, packet,
               sizeof(packet), &length) == AppleMtpSuccess);
    assert(AppleMtpBuildSetReportPacket(
               12, 4, AppleMtpOutputReport, setReport, sizeof(setReport),
               packet, sizeof(packet), &length) == AppleMtpSuccess);
    ParsePacketAndMessage(packet, length, &packetView, &message);
    assert(message.Flags == 0x40U && message.PayloadLength == 3U);
    assert(AppleMtpBuildSetReportPacket(
               12, 4, AppleMtpInputReport, setReport, sizeof(setReport),
               packet, sizeof(packet), &length) ==
           AppleMtpUnsupportedMessage);

    assert(AppleMtpBuildMessagePacket(
               APPLE_DOCKCHANNEL_CHANNEL_COMMAND, 13, 5,
               AppleMtpFeatureReport, AppleMtpGetReport, 0x12345678U,
               ackPayload, sizeof(ackPayload), packet, sizeof(packet),
               &length) == AppleMtpSuccess);
    ParsePacketAndMessage(packet, length, &packetView, &message);
    assert(AppleMtpValidateAck(
               &message, 13, 5, AppleMtpFeatureReport, AppleMtpGetReport,
               0x10, &ack) == AppleMtpSuccess);
    assert(ack.ReturnCode == 0x12345678U && ack.ResponseLength == 2U &&
           ack.Response[0] == 0xaaU && ack.Response[1] == 0xbbU);
    assert(AppleMtpValidateAck(
               &message, 14, 5, AppleMtpFeatureReport, AppleMtpGetReport,
               0x10, &ack) == AppleMtpInvalidSequence);
}

static size_t
BuildInitPayload(uint8_t *Payload, uint16_t FirstBlockType, int IncludeTerminator)
{
    static const uint8_t descriptor[] = {
        0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0xc0
    };
    static const uint8_t product[] = "Keyboard";
    size_t offset = 0U;

    memset(Payload, 0, 96);
    Payload[0] = APPLE_MTP_EVENT_INIT;
    Payload[1] = 1U;
    Payload[2] = 0U;
    Payload[3] = 2U;
    memcpy(Payload + 4, "keyboard", 8);
    Payload[20] = 0U;
    Payload[21] = 0U;
    offset = APPLE_MTP_INIT_HEADER_SIZE;

    WriteLe16(Payload + offset, FirstBlockType);
    WriteLe16(Payload + offset + 2U, (uint16_t)sizeof(descriptor));
    memcpy(Payload + offset + 4U, descriptor, sizeof(descriptor));
    offset += 4U + sizeof(descriptor);

    WriteLe16(Payload + offset, APPLE_MTP_INIT_PRODUCT_NAME);
    WriteLe16(Payload + offset + 2U, (uint16_t)sizeof(product));
    memcpy(Payload + offset + 4U, product, sizeof(product));
    offset += 4U + sizeof(product);

    if (IncludeTerminator) {
        WriteLe16(Payload + offset, APPLE_MTP_INIT_TERMINATOR);
        WriteLe16(Payload + offset + 2U, 6U);
        offset += 10U;
    }
    return offset;
}

static void
TestControlEventsAndInitBlocks(void)
{
    uint8_t payload[96];
    uint8_t packet[160];
    static const uint8_t ready[] = { 0xf1, 2, 0x34, 0x12 };
    static const uint8_t gpio[] = { 0xa0, 2, 7, 0, 3 };
    static const uint8_t unsupported[] = { 0x95, 2, 0, 0 };
    APPLE_DOCKCHANNEL_PACKET_VIEW packetView;
    APPLE_MTP_MESSAGE_VIEW message;
    APPLE_MTP_CONTROL_EVENT_VIEW event;
    APPLE_MTP_CONTROL_COMMAND_VIEW command;
    APPLE_MTP_INIT_BLOCK_ITERATOR iterator;
    APPLE_MTP_INIT_BLOCK_VIEW block;
    size_t payloadLength;
    size_t length;

    payloadLength = BuildInitPayload(payload, APPLE_MTP_INIT_HID_DESCRIPTOR, 1);
    assert(AppleMtpBuildMessagePacket(
               APPLE_DOCKCHANNEL_CHANNEL_REPORT, 1, 0,
               AppleMtpInputReport, AppleMtpSetReport, 0U, payload,
               payloadLength, packet, sizeof(packet), &length) ==
           AppleMtpSuccess);
    ParsePacketAndMessage(packet, length, &packetView, &message);
    assert(AppleMtpParseControlEvent(&message, &event) == AppleMtpSuccess);
    assert(event.Kind == AppleMtpControlEventInit &&
           event.Init.Interface == 2U &&
           event.Init.InterfaceKind == AppleMtpInterfaceKeyboard &&
           event.Init.InterfaceNameLength == 8U);
    assert(AppleMtpInitBlockIteratorInitialize(&event.Init, &iterator) ==
           AppleMtpSuccess);
    assert(AppleMtpInitBlockIteratorNext(&iterator, &block) == AppleMtpSuccess);
    assert(block.Type == APPLE_MTP_INIT_HID_DESCRIPTOR && block.Length == 7U);
    assert(AppleMtpInitBlockIteratorNext(&iterator, &block) == AppleMtpSuccess);
    assert(block.Type == APPLE_MTP_INIT_PRODUCT_NAME &&
           block.StringLength == 8U &&
           memcmp(block.String, "Keyboard", 8) == 0);
    assert(AppleMtpInitBlockIteratorNext(&iterator, &block) == AppleMtpSuccess);
    assert(block.Type == APPLE_MTP_INIT_TERMINATOR && block.Length == 6U);
    assert(AppleMtpInitBlockIteratorNext(&iterator, &block) ==
           AppleMtpEndOfBlocks);

    payloadLength = BuildInitPayload(payload, 9U, 1);
    assert(AppleMtpBuildMessagePacket(
               0x12U, 1, 0, AppleMtpInputReport, AppleMtpSetReport, 0,
               payload, payloadLength, packet, sizeof(packet), &length) ==
           AppleMtpSuccess);
    ParsePacketAndMessage(packet, length, &packetView, &message);
    assert(AppleMtpParseControlEvent(&message, &event) ==
           AppleMtpUnsupportedMessage);

    payloadLength = BuildInitPayload(
        payload, APPLE_MTP_INIT_HID_DESCRIPTOR, 0);
    assert(AppleMtpBuildMessagePacket(
               0x12U, 1, 0, AppleMtpInputReport, AppleMtpSetReport, 0,
               payload, payloadLength, packet, sizeof(packet), &length) ==
           AppleMtpSuccess);
    ParsePacketAndMessage(packet, length, &packetView, &message);
    assert(AppleMtpParseControlEvent(&message, &event) ==
           AppleMtpMalformedMessage);

    assert(AppleMtpBuildMessagePacket(
               0x12U, 2, 0, AppleMtpInputReport, AppleMtpSetReport, 0,
               ready, sizeof(ready), packet, sizeof(packet), &length) ==
           AppleMtpSuccess);
    ParsePacketAndMessage(packet, length, &packetView, &message);
    assert(AppleMtpParseControlEvent(&message, &event) == AppleMtpSuccess);
    assert(event.Kind == AppleMtpControlEventReady &&
           event.Ready.Interface == 2U && event.Ready.Unknown == 0x1234U);

    assert(AppleMtpBuildMessagePacket(
               0x12U, 3, 0, AppleMtpInputReport, AppleMtpSetReport, 0,
               gpio, sizeof(gpio), packet, sizeof(packet), &length) ==
           AppleMtpSuccess);
    ParsePacketAndMessage(packet, length, &packetView, &message);
    assert(AppleMtpParseControlEvent(&message, &event) == AppleMtpSuccess);
    assert(event.Kind == AppleMtpControlEventGpio && event.Gpio.Gpio == 7U);
    assert(AppleMtpBuildGpioAckPacket(
               4, &event.Gpio, 0, packet, sizeof(packet), &length) ==
           AppleMtpSuccess);
    ParsePacketAndMessage(packet, length, &packetView, &message);
    assert(AppleMtpParseControlCommand(&message, &command) == AppleMtpSuccess);
    assert(command.Kind == AppleMtpControlCommandGpioAck &&
           command.EmbeddedGpioCommandLength == 5U);

    {
        /* J514s (M3 Pro) MTP emits 20-byte 0xa0 GPIO reset-pulse requests. */
        static const uint8_t gpio20[20] = {
            0xa0, 1, 0xa7, 0, 3, 0, 0, 0, 0, 0,
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0
        };
        assert(AppleMtpBuildMessagePacket(
                   0x12U, 6, 0, AppleMtpInputReport, AppleMtpSetReport, 0,
                   gpio20, sizeof(gpio20), packet, sizeof(packet), &length) ==
               AppleMtpSuccess);
        ParsePacketAndMessage(packet, length, &packetView, &message);
        assert(AppleMtpParseControlEvent(&message, &event) == AppleMtpSuccess);
        assert(event.Kind == AppleMtpControlEventGpio &&
               event.Gpio.Interface == 1U && event.Gpio.Gpio == 0xa7U &&
               event.Gpio.Command == 3U && event.Gpio.WireLength == 20U);
        assert(AppleMtpBuildGpioAckPacket(
                   7, &event.Gpio, 0, packet, sizeof(packet), &length) ==
               AppleMtpSuccess);
        ParsePacketAndMessage(packet, length, &packetView, &message);
        assert(AppleMtpParseControlCommand(&message, &command) ==
               AppleMtpSuccess);
        assert(command.Kind == AppleMtpControlCommandGpioAck &&
               command.TargetInterface == 1U &&
               command.GpioReturnCode == 0U &&
               command.EmbeddedGpioCommandLength == 20U &&
               memcmp(command.EmbeddedGpioCommand, gpio20, 20U) == 0);
    }

    assert(AppleMtpBuildMessagePacket(
               0x11U, 5, 0, AppleMtpFeatureReport, AppleMtpSetReport, 0,
               unsupported, sizeof(unsupported), packet, sizeof(packet),
               &length) == AppleMtpSuccess);
    ParsePacketAndMessage(packet, length, &packetView, &message);
    assert(AppleMtpParseControlCommand(&message, &command) ==
           AppleMtpMalformedMessage);
}

static void
TestFirmwareCommand(void)
{
    uint8_t packet[128];
    APPLE_DOCKCHANNEL_PACKET_VIEW packetView;
    APPLE_MTP_MESSAGE_VIEW message;
    APPLE_MTP_CONTROL_COMMAND_VIEW command;
    size_t length;

    assert(AppleMtpBuildSendFirmwarePacket(
               6U, 3U, UINT64_C(0x123456789abcdef0), 0x4321U,
               packet, sizeof(packet), &length) == AppleMtpSuccess);
    ParsePacketAndMessage(packet, length, &packetView, &message);
    assert(AppleMtpParseControlCommand(&message, &command) ==
           AppleMtpSuccess);
    assert(command.Kind == AppleMtpControlCommandFirmware &&
           command.TargetInterface == 3U &&
           command.FirmwareAddress == UINT64_C(0x123456789abcdef0) &&
           command.FirmwareSize == 0x4321U);
    assert(AppleMtpBuildSendFirmwarePacket(
               6U, 0U, 1U, 1U, packet, sizeof(packet), &length) ==
           AppleMtpInvalidInterface);
    assert(AppleMtpBuildSendFirmwarePacket(
               6U, 3U, 0U, 1U, packet, sizeof(packet), &length) ==
           AppleMtpInvalidArgument);
}

static void
TestBootstrapStateAndGpio(void)
{
    static const uint8_t gpioName[] = "afe-reset";
    static const uint8_t gpioWire[] = { 0xa0, 3, 0xa7, 0, 3 };
    APPLE_MTP_BOOTSTRAP_CONTEXT keyboard;
    APPLE_MTP_BOOTSTRAP_CONTEXT stm;
    APPLE_MTP_BOOTSTRAP_CONTEXT touch;
    APPLE_MTP_BOOTSTRAP_CONTEXT touchMethod2;
    APPLE_MTP_GPIO_REQUIREMENT controlGpio;
    APPLE_MTP_INIT_BLOCK_VIEW block;
    APPLE_MTP_GPIO_EVENT_VIEW event;
    uint32_t connectionIndex;

    memset(&block, 0, sizeof(block));
    block.Type = APPLE_MTP_INIT_GPIO_REQUEST;
    block.GpioUnknown = 1U;
    block.GpioId = 0xa7U;
    block.String = gpioName;
    block.StringLength = sizeof(gpioName) - 1U;
    event.Interface = 3U;
    event.Gpio = 0xa7U;
    event.Command = 3U;
    event.WireData = gpioWire;
    event.WireLength = sizeof(gpioWire);

    memset(&controlGpio, 0, sizeof(controlGpio));
    block.GpioId = 0xa8U;
    block.String = (const uint8_t *)"stm-reset";
    block.StringLength = 9U;
    assert(AppleMtpRecordGpioRequirement(&controlGpio, &block) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpGpioConnectionIndex(
               &controlGpio, &connectionIndex) == AppleMtpBootstrapSuccess &&
           connectionIndex == APPLE_MTP_GPIO_CONNECTION_STM_RESET);
    /* INIT token values vary by firmware generation; the exact name is the
     * stable binding key and the tokens remain available for the ACK. */
    controlGpio.Unknown = 0x55U;
    controlGpio.Id = 0x44U;
    assert(AppleMtpGpioConnectionIndex(
               &controlGpio, &connectionIndex) == AppleMtpBootstrapSuccess &&
           connectionIndex == APPLE_MTP_GPIO_CONNECTION_STM_RESET);
    event.Interface = 4U;
    event.Gpio = 0x44U;
    assert(AppleMtpGpioRequirementMatches(
               &controlGpio, 4U, &event) == AppleMtpBootstrapSuccess);
    event.Interface = 3U;
    event.Gpio = 0xa7U;
    block.GpioId = 0xa7U;
    block.String = gpioName;
    block.StringLength = sizeof(gpioName) - 1U;

    assert(AppleMtpBootstrapInitialize(
               &keyboard, AppleMtpInterfaceKeyboard, 2U) ==
           AppleMtpBootstrapSuccess);
    assert(!keyboard.RequiresFirmware);
    assert(AppleMtpBootstrapResourcesReady(&keyboard, 0, 0) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapNextCommand(&keyboard) ==
           AppleMtpBootstrapCommandEnable);
    assert(AppleMtpBootstrapCommandSent(
               &keyboard, AppleMtpBootstrapCommandEnable) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandComplete(
               &keyboard, AppleMtpBootstrapCommandEnable, 0U) ==
           AppleMtpBootstrapSuccess);
    assert(keyboard.State == AppleMtpBootstrapReady);
    assert(AppleMtpBootstrapRestart(&keyboard) ==
           AppleMtpBootstrapSuccess);
    assert(keyboard.State == AppleMtpBootstrapReady);
    assert(AppleMtpBootstrapObserveReady(&keyboard, keyboard.Interface) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapPowerLost(NULL) ==
           AppleMtpBootstrapInvalidArgument);
    assert(AppleMtpBootstrapPowerLost(&keyboard) ==
           AppleMtpBootstrapSuccess);
    assert(keyboard.State == AppleMtpBootstrapNeedResources &&
           keyboard.InterfaceKind == AppleMtpInterfaceKeyboard &&
           !keyboard.ReadyObserved);

    assert(AppleMtpBootstrapInitialize(
               &stm, AppleMtpInterfaceStm, 3U) ==
           AppleMtpBootstrapSuccess);
    assert(!stm.RequiresFirmware);
    block.GpioId = 0xa8U;
    block.String = (const uint8_t *)"stm-reset";
    block.StringLength = 9U;
    assert(AppleMtpBootstrapRecordGpio(&stm, &block) ==
           AppleMtpBootstrapSuccess);
    assert(stm.Gpio.Present && stm.Gpio.Unknown == 1U &&
           stm.Gpio.Id == 0xa8U);
    assert(AppleMtpBootstrapResourcesReady(&stm, 1, 0) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapNextCommand(&stm) ==
           AppleMtpBootstrapCommandEnable);
    assert(AppleMtpBootstrapCommandSent(
               &stm, AppleMtpBootstrapCommandEnable) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandComplete(
               &stm, AppleMtpBootstrapCommandEnable, 0U) ==
           AppleMtpBootstrapSuccess);
    assert(stm.State == AppleMtpBootstrapReady);
    assert(AppleMtpBootstrapObserveReady(&stm, 3U) ==
           AppleMtpBootstrapSuccess);

    block.GpioId = 0xa7U;
    block.String = gpioName;
    block.StringLength = sizeof(gpioName) - 1U;

    assert(AppleMtpBootstrapInitialize(
               &touch, AppleMtpInterfaceMultiTouch, 3U) ==
           AppleMtpBootstrapSuccess);
    assert(touch.RequiresFirmware);
    assert(AppleMtpBootstrapRecordGpio(&touch, &block) ==
           AppleMtpBootstrapSuccess);
    assert(touch.Gpio.Present && touch.Gpio.Unknown == 1U &&
           touch.Gpio.Id == 0xa7U &&
           touch.Gpio.NameLength == sizeof(gpioName) - 1U &&
           memcmp(touch.Gpio.Name, gpioName, sizeof(gpioName) - 1U) == 0);
    assert(AppleMtpBootstrapResourcesReady(&touch, 0, 0) ==
           AppleMtpBootstrapMissingResource);
    assert(touch.State == AppleMtpBootstrapFailed);
    assert(AppleMtpBootstrapRestart(&touch) ==
           AppleMtpBootstrapSuccess);
    assert(touch.State == AppleMtpBootstrapNeedResources &&
           touch.InterfaceKind == AppleMtpInterfaceMultiTouch &&
           touch.Interface == 3U && touch.RequiresFirmware &&
           touch.Gpio.Present && touch.Gpio.Id == 0xa7U);
    assert(AppleMtpBootstrapRecordGpio(&touch, &block) ==
           AppleMtpBootstrapInvalidGpio);
    /* A coprocessor that lost power has to be given its firmware again, but
     * keeps the reset line its INIT asked for. */
    touch.State = AppleMtpBootstrapReady;
    touch.ReadyObserved = 1;
    assert(AppleMtpBootstrapPowerLost(&touch) ==
           AppleMtpBootstrapSuccess);
    assert(touch.State == AppleMtpBootstrapNeedResources &&
           touch.RequiresFirmware && !touch.ReadyObserved &&
           touch.Interface == 3U && touch.Gpio.Present &&
           touch.Gpio.Id == 0xa7U);

    assert(AppleMtpBootstrapInitialize(
               &touch, AppleMtpInterfaceMultiTouch, 3U) ==
           AppleMtpBootstrapSuccess);
    block.GpioId = 0U;
    assert(AppleMtpBootstrapRecordGpio(&touch, &block) ==
           AppleMtpBootstrapInvalidGpio);
    block.GpioId = 0xa7U;

    assert(AppleMtpBootstrapInitialize(
               &touch, AppleMtpInterfaceMultiTouch, 3U) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapRecordGpio(&touch, &block) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapResourcesReady(&touch, 1, 1) ==
           AppleMtpBootstrapSuccess);
    assert(touch.PowerMethod == APPLE_MTP_POWER_METHOD_DIRECT);
    assert(AppleMtpBootstrapCommandSent(
               &touch, AppleMtpBootstrapCommandEnable) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandComplete(
               &touch, AppleMtpBootstrapCommandEnable, 0U) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapNextCommand(&touch) ==
           AppleMtpBootstrapCommandFirmware);
    assert(AppleMtpBootstrapCommandSent(
               &touch, AppleMtpBootstrapCommandFirmware) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandComplete(
               &touch, AppleMtpBootstrapCommandFirmware, 0U) ==
           AppleMtpBootstrapSuccess);
    /* J414s follows Asahi: method 1 sends one command per reset state. */
    assert(AppleMtpBootstrapNextCommand(&touch) ==
           AppleMtpBootstrapCommandResetAssertWill);
    assert(AppleMtpBootstrapCommandSent(
               &touch, AppleMtpBootstrapCommandResetAssertWill) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandComplete(
               &touch, AppleMtpBootstrapCommandResetAssertWill, 0U) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapNextCommand(&touch) ==
           AppleMtpBootstrapCommandResetReleaseWill);
    assert(AppleMtpBootstrapCommandSent(
               &touch, AppleMtpBootstrapCommandResetReleaseWill) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandComplete(
               &touch, AppleMtpBootstrapCommandResetReleaseWill, 0U) ==
           AppleMtpBootstrapSuccess);
    assert(touch.State == AppleMtpBootstrapWaitReady);
    assert(AppleMtpBootstrapCommandSent(
               &touch, AppleMtpBootstrapCommandResetReleaseHas) ==
           AppleMtpBootstrapInvalidState);
    assert(AppleMtpBootstrapMatchGpioEvent(&touch, &event) ==
           AppleMtpBootstrapSuccess);
    event.Gpio = 0xa8U;
    assert(AppleMtpBootstrapMatchGpioEvent(&touch, &event) ==
           AppleMtpBootstrapInvalidGpio);
    event.Gpio = 0xa7U;
    assert(AppleMtpBootstrapObserveReady(&touch, 3U) ==
           AppleMtpBootstrapSuccess);
    assert(touch.State == AppleMtpBootstrapReady);

    /* A firmware endpoint without a reset GPIO retains M5 method 2. */
    assert(AppleMtpBootstrapInitialize(
               &touchMethod2, AppleMtpInterfaceMultiTouch, 3U) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapResourcesReady(&touchMethod2, 1, 1) ==
           AppleMtpBootstrapSuccess);
    assert(touchMethod2.PowerMethod ==
           APPLE_MTP_POWER_METHOD_TRANSACTIONAL);
    assert(AppleMtpBootstrapCommandSent(
               &touchMethod2, AppleMtpBootstrapCommandEnable) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandComplete(
               &touchMethod2, AppleMtpBootstrapCommandEnable, 0U) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandSent(
               &touchMethod2, AppleMtpBootstrapCommandFirmware) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandComplete(
               &touchMethod2, AppleMtpBootstrapCommandFirmware, 0U) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandSent(
               &touchMethod2, AppleMtpBootstrapCommandResetAssertWill) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandComplete(
               &touchMethod2, AppleMtpBootstrapCommandResetAssertWill, 0U) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapNextCommand(&touchMethod2) ==
           AppleMtpBootstrapCommandResetAssertHas);
    assert(AppleMtpBootstrapCommandSent(
               &touchMethod2, AppleMtpBootstrapCommandResetAssertHas) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandComplete(
               &touchMethod2, AppleMtpBootstrapCommandResetAssertHas, 0U) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandSent(
               &touchMethod2, AppleMtpBootstrapCommandResetReleaseWill) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandComplete(
               &touchMethod2, AppleMtpBootstrapCommandResetReleaseWill, 0U) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapNextCommand(&touchMethod2) ==
           AppleMtpBootstrapCommandResetReleaseHas);
    assert(AppleMtpBootstrapCommandSent(
               &touchMethod2, AppleMtpBootstrapCommandResetReleaseHas) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandComplete(
               &touchMethod2, AppleMtpBootstrapCommandResetReleaseHas, 0U) ==
           AppleMtpBootstrapSuccess);
    assert(touchMethod2.State == AppleMtpBootstrapWaitReady);

    assert(AppleMtpBootstrapInitialize(
               &touch, AppleMtpInterfaceMultiTouch, 3U) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapResourcesReady(&touch, 1, 0) ==
           AppleMtpBootstrapMissingResource);
    assert(touch.State == AppleMtpBootstrapFailed);
}

static void
TestFirmwareContainer(void)
{
    uint8_t container[64];
    uint8_t output[16];
    APPLE_MTP_FIRMWARE_VIEW view;
    size_t length;

    memset(container, 0, sizeof(container));
    WriteLe32(container, APPLE_MTP_FIRMWARE_MAGIC);
    WriteLe32(container + 4U, APPLE_MTP_FIRMWARE_VERSION);
    WriteLe32(container + 8U, APPLE_MTP_FIRMWARE_HEADER_SIZE);
    WriteLe32(container + 12U, 8U);
    WriteLe32(container + 16U, 2U);
    memcpy(container + APPLE_MTP_FIRMWARE_HEADER_SIZE,
           "ABCDEFGH", 8U);

    assert(AppleMtpParseFirmwareContainer(
               container, 28U, &view) == AppleMtpBootstrapSuccess);
    assert(view.DataLength == 8U && view.InterfaceOffset == 2U);
    assert(AppleMtpPrepareFirmwarePayload(
               container, 28U, 3U, output, sizeof(output), &length) ==
           AppleMtpBootstrapSuccess);
    assert(length == 8U && output[0] == 'A' && output[1] == 'B' &&
           output[2] == 3U && output[7] == 'H');
    assert(AppleMtpPrepareFirmwarePayload(
               container, 28U, 3U, output, 7U, &length) ==
           AppleMtpBootstrapBufferTooSmall);

    WriteLe32(container + 16U, 8U);
    assert(AppleMtpParseFirmwareContainer(
               container, 28U, &view) ==
           AppleMtpBootstrapInvalidFirmware);
    WriteLe32(container + 16U, 2U);
    WriteLe32(container, 0U);
    assert(AppleMtpParseFirmwareContainer(
               container, 28U, &view) ==
           AppleMtpBootstrapInvalidFirmware);
}

static void
TestHidExtraction(void)
{
    static const uint8_t withIds[] = {
        0x85, 0x07, 0x75, 0x08, 0x95, 0x02, 0x81, 0x02
    };
    static const uint8_t noIds[] = {
        0x75, 0x08, 0x95, 0x02, 0x81, 0x02
    };
    static const uint8_t badId[] = { 0x85, 0x00 };
    static const uint8_t truncated[] = { 0xfe, 4, 1, 0xaa };
    static const uint8_t keyboard[] = { 7, 0x02, 0x04, 0, 0 };
    static const uint8_t zeroId[] = { 0 };
    static const uint8_t touch[] = { 0x10, 1, 2, 3, 4, 5 };
    uint8_t packet[128];
    APPLE_DOCKCHANNEL_PACKET_VIEW packetView;
    APPLE_MTP_HID_REPORT_VIEW report;
    size_t length;
    int usesIds;

    assert(AppleMtpHidDescriptorUsesReportIds(
               withIds, sizeof(withIds), &usesIds) == AppleMtpSuccess &&
           usesIds);
    assert(AppleMtpHidDescriptorUsesReportIds(
               noIds, sizeof(noIds), &usesIds) == AppleMtpSuccess &&
           !usesIds);
    assert(AppleMtpHidDescriptorUsesReportIds(
               badId, sizeof(badId), &usesIds) == AppleMtpMalformedMessage);
    assert(AppleMtpHidDescriptorUsesReportIds(
               truncated, sizeof(truncated), &usesIds) ==
           AppleMtpMalformedMessage);

    assert(AppleMtpBuildMessagePacket(
               0x12U, 1, 2, AppleMtpInputReport, AppleMtpSetReport, 0,
               keyboard, sizeof(keyboard), packet, sizeof(packet), &length) ==
           AppleMtpSuccess);
    assert(AppleDockChannelParsePacket(packet, length, &packetView) ==
           AppleDockChannelSuccess);
    assert(AppleMtpExtractKeyboardReport(
               &packetView, 2, 1, sizeof(keyboard), &report) ==
           AppleMtpSuccess);
    assert(report.EndpointKind == AppleMtpHidKeyboard &&
           report.ReportId == 7U && report.ReportPayloadLength == 4U &&
           report.ReportPayload[0] == 0x02U);
    assert(AppleMtpExtractKeyboardReport(
               &packetView, 3, 1, sizeof(keyboard), &report) ==
           AppleMtpInvalidInterface);
    assert(AppleMtpExtractKeyboardReport(
               &packetView, 2, 1, sizeof(keyboard) - 1U, &report) ==
           AppleMtpInvalidLength);

    assert(AppleMtpBuildMessagePacket(
               0x12U, 2, 2, AppleMtpInputReport, AppleMtpSetReport, 0,
               zeroId, sizeof(zeroId), packet, sizeof(packet), &length) ==
           AppleMtpSuccess);
    assert(AppleDockChannelParsePacket(packet, length, &packetView) ==
           AppleDockChannelSuccess);
    memset(&report, 0xa5, sizeof(report));
    assert(AppleMtpExtractKeyboardReport(
               &packetView, 2, 1, sizeof(zeroId), &report) ==
           AppleMtpMalformedMessage);
    assert(report.WireReport == NULL && report.ReportPayload == NULL &&
           report.WireReportLength == 0U && report.ReportPayloadLength == 0U);

    assert(AppleMtpBuildMessagePacket(
               0x12U, 2, 3, AppleMtpInputReport, AppleMtpSetReport, 0,
               touch, sizeof(touch), packet, sizeof(packet), &length) ==
           AppleMtpSuccess);
    assert(AppleDockChannelParsePacket(packet, length, &packetView) ==
           AppleDockChannelSuccess);
    assert(AppleMtpExtractMultiTouchReport(
               &packetView, 3, 0, sizeof(touch), &report) == AppleMtpSuccess);
    assert(report.EndpointKind == AppleMtpHidMultiTouch &&
           report.ReportId == 0U && report.ReportPayloadLength ==
           sizeof(touch) && report.ReportPayload == report.WireReport);
}

static void
TestActuatorBootstrapAndExtraction(void)
{
    /* Wire evidence: the Taptic Engine is the MTP "actuator" HID interface
     * (t602x-j414-j416.dtsi &mtp_hid { actuator {}; }); the coprocessor
     * configures it on CMD_ENABLE_INTERFACE and then reports EVENT_READY
     * ("actuator_cr.c: Actuator interface configuration completed"). */
    static const uint8_t inputReport[] = { 0x0b, 0x01, 0x02 };
    static const uint8_t hapticCommand[] = { 0x0b, 0x5aU };
    APPLE_MTP_BOOTSTRAP_CONTEXT actuator;
    APPLE_MTP_INTERFACE_KIND kind;
    APPLE_DOCKCHANNEL_PACKET_VIEW packetView;
    APPLE_MTP_MESSAGE_VIEW message;
    APPLE_MTP_HID_REPORT_VIEW report;
    uint8_t packet[64];
    size_t length;

    assert(AppleMtpClassifyInterfaceName(
               (const uint8_t *)"actuator", 8U, &kind) == AppleMtpSuccess &&
           kind == AppleMtpInterfaceActuator);

    /* STM is deliberately enabled first as the global identity/order
     * barrier. Interfaces we still do not support remain fail-closed. */
    assert(AppleMtpBootstrapInitialize(
               &actuator, AppleMtpInterfaceStm, 3U) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapInitialize(
               &actuator, AppleMtpInterfaceTrackpadAccelerator, 5U) ==
           AppleMtpBootstrapInvalidArgument);

    /* The actuator is enable-only: no firmware payload, no reset GPIO. */
    assert(AppleMtpBootstrapInitialize(
               &actuator, AppleMtpInterfaceActuator, 4U) ==
           AppleMtpBootstrapSuccess);
    assert(!actuator.RequiresFirmware);
    assert(!actuator.Gpio.Present);
    assert(AppleMtpBootstrapResourcesReady(&actuator, 0, 0) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapNextCommand(&actuator) ==
           AppleMtpBootstrapCommandEnable);
    assert(AppleMtpBootstrapCommandSent(
               &actuator, AppleMtpBootstrapCommandEnable) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandComplete(
               &actuator, AppleMtpBootstrapCommandEnable, 0U) ==
           AppleMtpBootstrapSuccess);
    assert(actuator.State == AppleMtpBootstrapReady);
    /* The firmware EVENT_READY that trails the enable ACK is benign. */
    assert(AppleMtpBootstrapObserveReady(&actuator, 4U) ==
           AppleMtpBootstrapSuccess);
    assert(actuator.State == AppleMtpBootstrapReady);
    /* A non-zero enable ACK fails only this endpoint. */
    assert(AppleMtpBootstrapInitialize(
               &actuator, AppleMtpInterfaceActuator, 4U) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapResourcesReady(&actuator, 0, 0) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandSent(
               &actuator, AppleMtpBootstrapCommandEnable) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandComplete(
               &actuator, AppleMtpBootstrapCommandEnable, 1U) ==
           AppleMtpBootstrapDeviceError);
    assert(actuator.State == AppleMtpBootstrapFailed);

    /* Input reports on the actuator interface parse like other endpoints. */
    assert(AppleMtpBuildMessagePacket(
               0x12U, 5, 4, AppleMtpInputReport, AppleMtpSetReport, 0,
               inputReport, sizeof(inputReport), packet, sizeof(packet),
               &length) == AppleMtpSuccess);
    assert(AppleDockChannelParsePacket(packet, length, &packetView) ==
           AppleDockChannelSuccess);
    assert(AppleMtpExtractActuatorReport(
               &packetView, 4, 1, sizeof(inputReport), &report) ==
           AppleMtpSuccess);
    assert(report.EndpointKind == AppleMtpHidActuator &&
           report.ReportId == 0x0bU && report.ReportPayloadLength == 2U &&
           report.ReportPayload[0] == 0x01U);
    assert(AppleMtpExtractActuatorReport(
               &packetView, 2, 1, sizeof(inputReport), &report) ==
           AppleMtpInvalidInterface);

    /* Host-driven haptic writes ride the ordinary SET_REPORT output path
     * (the exact report IDs come from the descriptor captured live). */
    assert(AppleMtpBuildSetReportPacket(
               6, 4, AppleMtpOutputReport, hapticCommand,
               sizeof(hapticCommand), packet, sizeof(packet), &length) ==
           AppleMtpSuccess);
    ParsePacketAndMessage(packet, length, &packetView, &message);
    assert(packetView.Interface == 4U && message.Flags == 0x40U &&
           message.PayloadLength == sizeof(hapticCommand) &&
           message.Payload[0] == 0x0bU && message.Payload[1] == 0x5aU);
}

static void
TestMalformedSubmessages(void)
{
    static const uint8_t payload[] = { 1, 2, 3 };
    uint8_t packet[64];
    APPLE_DOCKCHANNEL_PACKET_VIEW packetView;
    APPLE_MTP_MESSAGE_VIEW message;
    size_t length;

    assert(AppleMtpBuildMessagePacket(
               0x12U, 1, 2, AppleMtpInputReport, AppleMtpSetReport, 0,
               payload, sizeof(payload), packet, sizeof(packet), &length) ==
           AppleMtpSuccess);
    packet[9] = 1U;
    RefreshChecksum(packet, length);
    assert(AppleDockChannelParsePacket(packet, length, &packetView) ==
           AppleDockChannelSuccess);
    assert(AppleMtpParseMessage(&packetView, &message) ==
           AppleMtpInvalidPadding);
    packet[9] = 0U;
    /*
     * A non-zero byte in the 4-byte alignment tail is accepted.  Apple's MTP
     * firmware emits exactly that: its ENABLE_INTERFACE acknowledgement
     * declares a one-byte payload and then writes the interface number into
     * the next byte.  Rejecting it stalled every bootstrap on real J414s
     * hardware.  The subheader's own reserved byte, checked above, stays
     * strict.
     */
    packet[19] = 1U;
    RefreshChecksum(packet, length);
    assert(AppleDockChannelParsePacket(packet, length, &packetView) ==
           AppleDockChannelSuccess);
    assert(AppleMtpParseMessage(&packetView, &message) == AppleMtpSuccess);
    packet[19] = 0U;
    WriteLe16(packet + 10, 8U);
    RefreshChecksum(packet, length);
    assert(AppleDockChannelParsePacket(packet, length, &packetView) ==
           AppleDockChannelSuccess);
    assert(AppleMtpParseMessage(&packetView, &message) ==
           AppleMtpInvalidLength);
}

/*
 * The exact bytes J414s hardware put on the DockChannel on 2026-07-29, taken
 * from an m1n1 EL2 MMIO trace (NTASI_MTP_TRACE=1).  This is the firmware's
 * acknowledgement of ENABLE_INTERFACE for the keyboard.  Before the padding
 * rule was relaxed, AppleMtpParseMessage rejected it as AppleMtpInvalidPadding
 * and the keyboard endpoint never left WaitEnable, so VhfCreate was never
 * called and Windows saw no HID child at all.
 */
static void
TestCapturedEnableInterfaceAck(void)
{
    /* header: 8-byte hdr, command channel 0x11, body 12, interface 0 */
    static const uint8_t captured[] = {
        0x08U, 0x11U, 0x0cU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
        /* subheader: flags 0x80, reserved 0, payloadLength = 1 */
        0x80U, 0x00U, 0x01U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
        /* payload: the command echo, then the interface in the pad tail */
        0xb4U, 0x02U, 0x00U, 0x00U,
        /* checksum: 0xffffffff - sum(le32 words) */
        0xc3U, 0xebU, 0xf2U, 0xffU
    };
    APPLE_DOCKCHANNEL_PACKET_VIEW packetView;
    APPLE_MTP_MESSAGE_VIEW message;
    uint32_t checksum;
    uint32_t sum = 0U;
    size_t offset;

    /* Prove the captured checksum really is what the device computed. */
    for (offset = 0; offset + 4U <= sizeof(captured) - 4U; offset += 4U)
        sum += ReadLe32(captured + offset);
    checksum = 0xffffffffU - sum;
    assert(checksum == ReadLe32(captured + sizeof(captured) - 4U));

    assert(AppleDockChannelParsePacket(captured, sizeof(captured),
                                       &packetView) ==
           AppleDockChannelSuccess);
    assert(packetView.Channel == APPLE_DOCKCHANNEL_CHANNEL_COMMAND);
    assert(AppleMtpParseMessage(&packetView, &message) == AppleMtpSuccess);
    /* Only the declared byte is payload; the interface stays out of it. */
    assert(message.PayloadLength == 1U);
    assert(message.Payload[0] == APPLE_MTP_COMMAND_ENABLE_INTERFACE);
}

static void
TestPrebootHandoffValidation(void)
{
    APPLE_MTP_PREBOOT_HANDOFF handoff;

    memset(&handoff, 0, sizeof(handoff));
    assert(!AppleMtpPrebootHandoffValidate(&handoff));

    handoff.Magic = APPLE_MTP_PREBOOT_HANDOFF_MAGIC;
    handoff.Version = APPLE_MTP_PREBOOT_HANDOFF_VERSION;
    handoff.Flags = APPLE_MTP_PREBOOT_FLAG_STM_READY |
                    APPLE_MTP_PREBOOT_FLAG_KB_READY |
                    APPLE_MTP_PREBOOT_FLAG_MT_READY;
    handoff.InitStreamLen = 12U;
    handoff.TxSeq[0] = 7U;
    handoff.TxSeq[1] = 2U;
    memcpy(handoff.InitStream, "AURORA-INIT!", 12U);
    handoff.Crc32 = AppleMtpPrebootHandoffComputeCrc32(&handoff);
    assert(AppleMtpPrebootHandoffValidate(&handoff));

    handoff.InitStream[4] ^= 0x55U;
    assert(!AppleMtpPrebootHandoffValidate(&handoff));
    handoff.InitStream[4] ^= 0x55U;
    assert(AppleMtpPrebootHandoffValidate(&handoff));

    handoff.InitStreamLen = APPLE_MTP_PREBOOT_HANDOFF_MAX_INIT + 1U;
    assert(!AppleMtpPrebootHandoffValidate(&handoff));
}

static void
TestKeyboardFnTranslation(void)
{
    static const uint8_t baseDesc[] = {
        0x05U, 0x01U, 0x09U, 0x06U, 0xA1U, 0x01U,
        0x85U, 0x01U, 0x75U, 0x08U, 0x95U, 0x09U, 0x81U, 0x02U,
        0xC0U
    };
    uint8_t desc[128];
    size_t newLen = 0U;
    int usesIds = 0;
    APPLE_KBD_FN_STATE state;
    APPLE_KBD_FN_OUTPUT out;
    uint8_t r[APPLE_KBD_FN_KEYBOARD_REPORT_LEN];

    /* Descriptor augmentation appends Report ID 0x53 Consumer TLC cleanly. */
    memcpy(desc, baseDesc, sizeof(baseDesc));
    assert(AppleKeyboardFnAugmentDescriptor(
               desc, sizeof(baseDesc), sizeof(desc), &newLen) == 1);
    assert(newLen > sizeof(baseDesc));
    assert(AppleMtpHidDescriptorUsesReportIds(desc, newLen, &usesIds) ==
           AppleMtpSuccess);
    assert(usesIds == 1);
    /* Reject too-small capacity cleanly. */
    assert(AppleKeyboardFnAugmentDescriptor(
               desc, sizeof(baseDesc), sizeof(baseDesc) + 4U, &newLen) == 0);

    /* Non-keyboard reports return 0 (pass through untouched). */
    AppleKeyboardFnReset(&state, APPLE_KBD_FN_MODE_MEDIA_FIRST);
    memset(r, 0, sizeof(r));
    r[0] = 0x52U;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 0);
    r[0] = 0x01U;
    assert(AppleKeyboardFnTranslateReport(&state, r, 8U, &out) == 0);

    /* F1/F2 emit Display Brightness Decrement / Increment on Report ID 0x53. */
    memset(r, 0, sizeof(r));
    r[0] = 0x01U;
    r[3] = 0x3AU; /* F1 */
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[3] == 0x00U);
    assert(out.EmitConsumer == 1);
    assert(out.ConsumerReport[0] == APPLE_KBD_FN_REPORT_ID_CONSUMER);
    assert(out.ConsumerReport[1] == (APPLE_KBD_CONS_BRIGHTNESS_DEC & 0xFFU));
    assert(out.ConsumerReport[2] == 0U);
    /* Release clears Consumer Control report. */
    r[3] = 0x00U;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.EmitConsumer == 1);
    assert(out.ConsumerReport[1] == 0U && out.ConsumerReport[2] == 0U);

    /* F2 Brightness Up + F12 Volume Up simultaneously. */
    r[3] = 0x3BU; /* F2 */
    r[4] = 0x45U; /* F12 */
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.EmitConsumer == 1);
    assert((uint16_t)(out.ConsumerReport[1] | (out.ConsumerReport[2] << 8)) ==
           (APPLE_KBD_CONS_BRIGHTNESS_INC | APPLE_KBD_CONS_VOL_INC));
    r[3] = 0x00U;
    r[4] = 0x00U;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.EmitConsumer == 1);
    assert(out.ConsumerReport[1] == 0U && out.ConsumerReport[2] == 0U);

    /* F3 -> Win+Tab, F4 -> Win+S. */
    r[3] = 0x3CU; /* F3 */
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[1] == 0x08U && out.KeyboardReport[3] == 0x2BU);
    assert(out.EmitConsumer == 0);
    r[3] = 0x00U;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[1] == 0x00U && out.KeyboardReport[3] == 0x00U);

    r[3] = 0x3DU; /* F4 */
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[1] == 0x08U && out.KeyboardReport[3] == 0x16U);
    r[3] = 0x00U;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);

    /* Alt+F4 passes through raw F4 (does not open Search). */
    r[1] = 0x04U; /* Left Alt */
    r[3] = 0x3DU; /* F4 */
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[1] == 0x04U && out.KeyboardReport[3] == 0x3DU);
    assert(out.EmitConsumer == 0);
    r[1] = 0x00U;
    r[3] = 0x00U;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);

    /* Fn+F1 sends raw F1, and releasing Fn before F1 stays latched raw! */
    r[3] = 0x3AU; /* F1 */
    r[9] = APPLE_KBD_FN_BYTE_MASK;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[3] == 0x3AU && out.EmitConsumer == 0);
    r[9] = 0x00U; /* release Fn while F1 still held */
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[3] == 0x3AU && out.EmitConsumer == 0);
    r[3] = 0x00U;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[3] == 0x00U && out.EmitConsumer == 0);

    /* F5/F6 drive keyboard backlight step edges + hold-repeat dir. */
    r[3] = 0x3FU; /* F6 */
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[3] == 0x00U);
    assert(out.KblStepDelta == 1 && out.KblRepeatDir == 1);
    /* Repeated packet while held does not double-fire press edge. */
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KblStepDelta == 0 && out.KblRepeatDir == 1);
    r[3] = 0x3EU; /* switch to F5 */
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KblStepDelta == -1 && out.KblRepeatDir == -1);
    r[3] = 0x00U;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KblStepDelta == 0 && out.KblRepeatDir == 0);

    /* Fn+Backspace -> Delete, Fn+Arrows -> Home/End/PgUp/PgDn with latch. */
    r[3] = 0x2AU; /* Backspace */
    r[9] = APPLE_KBD_FN_BYTE_MASK;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[3] == 0x4CU); /* Delete */
    r[9] = 0x00U; /* release Fn early: stays Delete until key up */
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[3] == 0x4CU);
    r[3] = 0x00U;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[3] == 0x00U);

    r[3] = 0x52U; /* Up + Fn -> PageUp */
    r[9] = APPLE_KBD_FN_BYTE_MASK;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[3] == 0x4BU);
    r[3] = 0x00U;
    r[9] = 0x00U;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);

    /* FnMode=2 (F-keys first): plain F11 is raw F11, Fn+F11 is Volume Down. */
    AppleKeyboardFnReset(&state, APPLE_KBD_FN_MODE_FKEYS_FIRST);
    r[3] = 0x44U; /* F11 */
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[3] == 0x44U && out.EmitConsumer == 0);
    r[3] = 0x00U;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    r[3] = 0x44U;
    r[9] = APPLE_KBD_FN_BYTE_MASK;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[3] == 0x00U && out.EmitConsumer == 1);
    assert((uint16_t)(out.ConsumerReport[1] | (out.ConsumerReport[2] << 8)) ==
           APPLE_KBD_CONS_VOL_DEC);

    /* Rollover error report passes through verbatim while tracking Fn/Globe edges. */
    AppleKeyboardFnReset(&state, APPLE_KBD_FN_MODE_MEDIA_FIRST);
    memset(r, 0, sizeof(r));
    r[0] = 0x01U;
    memset(&r[3], 0x01U, 6U);
    r[9] = APPLE_KBD_FN_BYTE_MASK;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(memcmp(out.KeyboardReport, r, sizeof(r)) == 0);
    assert(out.EmitGlobe == 1);
    assert(out.GlobeReport[0] == APPLE_KBD_FN_REPORT_ID_GLOBE &&
           out.GlobeReport[1] == 1U);

    r[9] = 0x00U;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(memcmp(out.KeyboardReport, r, sizeof(r)) == 0);
    assert(out.EmitGlobe == 1);
    assert(out.GlobeReport[0] == APPLE_KBD_FN_REPORT_ID_GLOBE &&
           out.GlobeReport[1] == 0U);

    memset(r, 0, sizeof(r));
    r[0] = 0x01U;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.EmitGlobe == 0);

    /* Releasing a previously held Fn during rollover emits Globe release immediately. */
    r[9] = APPLE_KBD_FN_BYTE_MASK;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.EmitGlobe == 1 && out.GlobeReport[1] == 1U);
    memset(&r[3], 0x01U, 6U);
    r[9] = 0x00U;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(memcmp(out.KeyboardReport, r, sizeof(r)) == 0);
    assert(out.EmitGlobe == 1 && out.GlobeReport[0] == APPLE_KBD_FN_REPORT_ID_GLOBE &&
           out.GlobeReport[1] == 0U);
    memset(r, 0, sizeof(r));
    r[0] = 0x01U;
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.EmitGlobe == 0);

    /* Modifier remapping: Command=Alt, Option=Win, Control=Control, Fn=Fn. */
    AppleKeyboardFnReset(&state, APPLE_KBD_FN_MODE_MEDIA_FIRST);
    AppleKeyboardFnSetModifierPolicy(&state, 1U, 0U);
    memset(r, 0, sizeof(r));
    r[0] = 0x01U;
    r[1] = 0x08U; /* LGUI (Command) -> LALT (Alt) */
    r[3] = 0x3DU; /* F4 -> Command+F4 becomes raw Alt+F4 */
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[1] == 0x04U && out.KeyboardReport[3] == 0x3DU &&
           out.EmitConsumer == 0);

    /* Option (0x04) -> Win (0x08), Control (0x01) stays Control (0x01). */
    memset(r, 0, sizeof(r));
    r[0] = 0x01U;
    r[1] = 0x05U; /* LCtrl + LAlt(Opt) */
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[1] == 0x09U); /* LCtrl + LGUI(Win) */

    /* Synthetic F3 (Mission Control -> Win+Tab) keeps real Win (0x08). */
    memset(r, 0, sizeof(r));
    r[0] = 0x01U;
    r[3] = 0x3CU; /* F3 */
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[1] == 0x08U && out.KeyboardReport[3] == 0x2BU);

    /* Optional SwapFnCtrl=1 swaps physical Fn <-> Left Control live. */
    AppleKeyboardFnSetModifierPolicy(&state, 1U, 1U);
    memset(r, 0, sizeof(r));
    r[0] = 0x01U;
    r[9] = APPLE_KBD_FN_BYTE_MASK; /* Physical Fn -> LCtrl */
    r[3] = 0x04U; /* 'a' */
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[1] == 0x01U &&
           (out.KeyboardReport[9] & APPLE_KBD_FN_BYTE_MASK) == 0U &&
           out.KeyboardReport[3] == 0x04U && out.EmitGlobe == 0);
    memset(r, 0, sizeof(r));
    r[0] = 0x01U;
    r[1] = 0x01U; /* Physical LCtrl -> Fn + F1 -> raw F1 */
    r[3] = 0x3AU; /* F1 */
    assert(AppleKeyboardFnTranslateReport(&state, r, sizeof(r), &out) == 1);
    assert(out.KeyboardReport[1] == 0x00U &&
           (out.KeyboardReport[9] & APPLE_KBD_FN_BYTE_MASK) != 0U &&
           out.KeyboardReport[3] == 0x3AU && out.EmitConsumer == 0 &&
           out.EmitGlobe == 1 && out.GlobeReport[0] == APPLE_KBD_FN_REPORT_ID_GLOBE &&
           out.GlobeReport[1] == 1U);
}

static void
TestKeyboardNewKeyPressDetection(void)
{
    uint8_t lastKeys[6] = { 0 };
    uint8_t r[APPLE_KBD_FN_KEYBOARD_REPORT_LEN];

    /* Pure modifier changes (Ctrl/Shift/Alt/Cmd/Fn) do not trigger DWT. */
    memset(r, 0, sizeof(r));
    r[0] = APPLE_KBD_FN_REPORT_ID_KEYBOARD;
    r[1] = 0x03U; /* LCtrl + LShift */
    r[9] = APPLE_KBD_FN_BYTE_MASK;
    assert(AppleKeyboardDetectNewKeyPress(lastKeys, r, sizeof(r)) == 0);

    /* Non-modifier key press triggers DWT once; repeat while held does not. */
    r[3] = 0x04U; /* 'a' */
    assert(AppleKeyboardDetectNewKeyPress(lastKeys, r, sizeof(r)) == 1);
    assert(AppleKeyboardDetectNewKeyPress(lastKeys, r, sizeof(r)) == 0);

    /* Rollover second key while first is held triggers DWT. */
    r[4] = 0x16U; /* 's' */
    assert(AppleKeyboardDetectNewKeyPress(lastKeys, r, sizeof(r)) == 1);

    /* Releasing keys never triggers DWT. */
    r[3] = 0x16U;
    r[4] = 0x00U;
    assert(AppleKeyboardDetectNewKeyPress(lastKeys, r, sizeof(r)) == 0);
    r[3] = 0x00U;
    assert(AppleKeyboardDetectNewKeyPress(lastKeys, r, sizeof(r)) == 0);

    /* Rollover error (6x 0x01) is ignored and preserves prior key state. */
    r[3] = 0x04U;
    assert(AppleKeyboardDetectNewKeyPress(lastKeys, r, sizeof(r)) == 1);
    memset(&r[3], 0x01U, 6U);
    assert(AppleKeyboardDetectNewKeyPress(lastKeys, r, sizeof(r)) == 0);
    memset(&r[3], 0x00U, 6U);
    r[3] = 0x04U;
    assert(AppleKeyboardDetectNewKeyPress(lastKeys, r, sizeof(r)) == 0);
}

static void
TestForceTouchHapticsAndWaveforms(void)
{
    APPLE_HAPTIC_STATE st;
    static const uint8_t factoryPress[18] = {
        0x01U, 0x23U, 0xa8U,
        0x03U, 0x04U, 0x22U, 0x48U, 0x49U,
        0x01U, 0x06U, 0x60U, 0x17U, 0x2dU,
        0x03U, 0x04U, 0x18U, 0x32U, 0x1eU
    };
    static const uint8_t factoryRelease[3] = { 0x01U, 0x14U, 0xa8U };
    uint8_t play[APPLE_TAPTIC_PLAY_REPORT_MAX];
    APPLE_HAPTIC_CONTACT c[3];
    size_t len;

    AppleTrackpadHapticsReset(&st);
    assert(AppleTrackpadHapticsStoreFactoryWaveform(
               &st, APPLE_TAPTIC_PRESS_WAVEFORM, factoryPress,
               sizeof(factoryPress)) == 1);
    assert(AppleTrackpadHapticsStoreFactoryWaveform(
               &st, APPLE_TAPTIC_RELEASE_WAVEFORM, factoryRelease,
               sizeof(factoryRelease)) == 1);
    /* Reject invalid bodies (too short or zero strength). */
    {
        uint8_t bad[3] = { 0x01U, 0x00U, 0xa8U };
        assert(AppleTrackpadHapticsStoreFactoryWaveform(
                   &st, APPLE_TAPTIC_PRESS_WAVEFORM, bad, 2U) == 0);
        assert(AppleTrackpadHapticsStoreFactoryWaveform(
                   &st, APPLE_TAPTIC_PRESS_WAVEFORM, bad, 3U) == 0);
    }

    /* Default Intensity=50, Medium reproduces factory strength verbatim. */
    len = AppleTrackpadHapticsBuildPlayReport(
        &st, AppleHapticEventPress, 0U, 0, play);
    assert(len == 1U + sizeof(factoryPress) &&
           play[0] == APPLE_TAPTIC_PLAY_WAVEFORM &&
           play[2] == 0x23U && play[3] == 0xa8U && play[5] == 0x04U);

    /* Intensity=0 mutes completely (no 0x53 sent). */
    AppleTrackpadHapticsConfigure(&st, 1, 0U, APPLE_HAPTIC_CLICK_MEDIUM, 0, 1);
    assert(AppleTrackpadHapticsBuildPlayReport(
               &st, AppleHapticEventPress, 0U, 0, play) == 0U);

    /* Intensity=1 + Light never rounds strength to 0 and mutes press tones. */
    AppleTrackpadHapticsConfigure(&st, 1, 1U, APPLE_HAPTIC_CLICK_LIGHT, 0, 1);
    len = AppleTrackpadHapticsBuildPlayReport(
        &st, AppleHapticEventPress, 0U, 0, play);
    assert(len == 1U + sizeof(factoryPress) && play[2] >= 1U &&
           play[2] < 0x23U && play[5] == 0U && play[10] == 0U);

    /* Intensity=100 + Firm scales up without uint8 wraparound. */
    AppleTrackpadHapticsConfigure(&st, 1, 100U, APPLE_HAPTIC_CLICK_FIRM, 0, 1);
    len = AppleTrackpadHapticsBuildPlayReport(
        &st, AppleHapticEventPress, 0U, 0, play);
    assert(len == 1U + sizeof(factoryPress) && play[2] > 0x23U && play[2] <= 255U);

    /* SilentClick mutes tone amplitudes and softens base strength. */
    AppleTrackpadHapticsConfigure(&st, 1, 50U, APPLE_HAPTIC_CLICK_MEDIUM, 1, 1);
    len = AppleTrackpadHapticsBuildPlayReport(
        &st, AppleHapticEventPress, 0U, 0, play);
    assert(len == 1U + sizeof(factoryPress) && play[2] < 0x23U &&
           play[2] >= 1U && play[5] == 0U && play[10] == 0U);

    /* DeepClick uses 1.375x press strength baseline. */
    AppleTrackpadHapticsConfigure(&st, 1, 50U, APPLE_HAPTIC_CLICK_MEDIUM, 0, 1);
    len = AppleTrackpadHapticsBuildPlayReport(
        &st, AppleHapticEventDeepPress, 0U, 0, play);
    assert(len >= 4U && play[0] == APPLE_TAPTIC_PLAY_WAVEFORM &&
           play[2] > 0x23U);

    /* Manual Trigger Report 0x43: NONE/STOP -> 0; CLICK/PRESS/RELEASE -> valid 0x53. */
    {
        uint8_t trig[8] = { 0x43U, APPLE_HAPTIC_ORDINAL_NONE, 50U, 0U, 0U, 0U, 0xe8U, 0x03U };
        assert(AppleTrackpadHapticsBuildManualTriggerReport(&st, trig, sizeof(trig), play) == 0U);
        trig[1] = APPLE_HAPTIC_ORDINAL_STOP;
        assert(AppleTrackpadHapticsBuildManualTriggerReport(&st, trig, sizeof(trig), play) == 0U);
        trig[1] = APPLE_HAPTIC_ORDINAL_CLICK;
        assert(AppleTrackpadHapticsBuildManualTriggerReport(&st, trig, sizeof(trig), play) > 0U);
        trig[1] = APPLE_HAPTIC_ORDINAL_RELEASE;
        assert(AppleTrackpadHapticsBuildManualTriggerReport(&st, trig, sizeof(trig), play) == 4U);
        trig[2] = 0U; /* muted manual trigger */
        assert(AppleTrackpadHapticsBuildManualTriggerReport(&st, trig, sizeof(trig), play) == 0U);
    }

    /* Force Touch EMA suppresses single-frame tap spike (140 -> 105 < 120). */
    AppleTrackpadHapticsResetForce(&st);
    c[0] = (APPLE_HAPTIC_CONTACT){ 0U, 0, 3000, 140U };
    assert(AppleTrackpadHapticsStepForce(&st, c, 1U, 99U, 98U, 1000ULL) ==
           AppleHapticEventNone);
    assert(st.ButtonDown == 0U);
    /* Second consecutive frame at 140 triggers Stage-1 Press. */
    assert(AppleTrackpadHapticsStepForce(&st, c, 1U, 99U, 98U, 1008ULL) ==
           AppleHapticEventPress);
    assert(st.ButtonDown == 1U);
    /* Deeper press past 500 triggers Stage-2 DeepPress, then DeepRelease. */
    c[0].Pressure = 560U;
    (void)AppleTrackpadHapticsStepForce(&st, c, 1U, 99U, 98U, 1016ULL);
    assert(AppleTrackpadHapticsStepForce(&st, c, 1U, 99U, 98U, 1024ULL) ==
           AppleHapticEventDeepPress || st.DeepDown == 1U);
    assert(st.DeepDown == 1U);
    c[0].Pressure = 280U;
    (void)AppleTrackpadHapticsStepForce(&st, c, 1U, 99U, 98U, 1032ULL);
    (void)AppleTrackpadHapticsStepForce(&st, c, 1U, 99U, 98U, 1040ULL);
    assert(st.DeepDown == 0U && st.ButtonDown == 1U);
    /* Release below 75 triggers Stage-1 Release. */
    c[0].Pressure = 30U;
    (void)AppleTrackpadHapticsStepForce(&st, c, 1U, 99U, 98U, 1048ULL);
    assert(AppleTrackpadHapticsStepForce(&st, c, 1U, 99U, 98U, 1056ULL) ==
           AppleHapticEventRelease || st.ButtonDown == 0U);
    assert(st.ButtonDown == 0U);

    /* Fast 2-finger scroll elevates threshold so pressure=200 does not false-click. */
    AppleTrackpadHapticsResetForce(&st);
    c[0] = (APPLE_HAPTIC_CONTACT){ 0U, 0, 3000, 60U };
    c[1] = (APPLE_HAPTIC_CONTACT){ 1U, 1000, 3000, 60U };
    assert(AppleTrackpadHapticsStepForce(&st, c, 2U, 99U, 98U, 2000ULL) ==
           AppleHapticEventNone);
    c[0].Y = 3400; c[1].Y = 3400; /* 4 mm in 10 ms = 400 mm/s scroll */
    c[0].Pressure = 200U; c[1].Pressure = 180U;
    assert(AppleTrackpadHapticsStepForce(&st, c, 2U, 99U, 98U, 2010ULL) ==
           AppleHapticEventNone);
    c[0].Y = 3800; c[1].Y = 3800;
    assert(AppleTrackpadHapticsStepForce(&st, c, 2U, 99U, 98U, 2020ULL) ==
           AppleHapticEventNone);
    assert(st.ButtonDown == 0U);
}

static void
TestBootstrapSendGateRaces(void)
{
    APPLE_MTP_BOOTSTRAP_CONTEXT mt;
    APPLE_MTP_BOOTSTRAP_SEND_GATE gate;
    int requeue = 0;

    assert(AppleMtpBootstrapInitialize(
               &mt, AppleMtpInterfaceMultiTouch, 3U) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapResourcesReady(&mt, 1, 1) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandSent(
               &mt, AppleMtpBootstrapCommandEnable) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapCommandComplete(
               &mt, AppleMtpBootstrapCommandEnable, 0U) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapNextCommand(&mt) ==
           AppleMtpBootstrapCommandFirmware);
    AppleMtpBootstrapSendGateInit(&gate);

    /* Stale command chosen outside the lock must be rejected BEFORE entering
     * the unlocked GPIO / settle window. */
    assert(AppleMtpBootstrapSendGateTryBegin(
               &gate, &mt, AppleMtpBootstrapCommandResetAssertHas, 0) == 0);
    assert(gate.InFlight == 0 && gate.RetryNeeded == 0);

    /* Any pending COMM command blocks entry without arming RetryNeeded. */
    assert(AppleMtpBootstrapSendGateTryBegin(
               &gate, &mt, AppleMtpBootstrapCommandFirmware, 1) == 0);
    assert(gate.InFlight == 0 && gate.RetryNeeded == 0);

    /* Pass A enters the unlocked window; Pass B is bounced and sets RetryNeeded.
     * When Pass A commits the send, ACK/timeout will drive progress so no
     * immediate requeue is needed. */
    assert(AppleMtpBootstrapSendGateTryBegin(
               &gate, &mt, AppleMtpBootstrapCommandFirmware, 0) == 1);
    assert(gate.InFlight == 1 && gate.RetryNeeded == 0);
    assert(AppleMtpBootstrapSendGateTryBegin(
               &gate, &mt, AppleMtpBootstrapCommandFirmware, 0) == 0);
    assert(gate.InFlight == 1 && gate.RetryNeeded == 1);
    assert(AppleMtpBootstrapSendGateCanCommit(
               &mt, AppleMtpBootstrapCommandFirmware, 0) == 1);
    AppleMtpBootstrapSendGateFinish(&gate, 1, &requeue);
    assert(gate.InFlight == 0 && gate.RetryNeeded == 0 && requeue == 0);

    /* Pass A enters the unlocked window; Pass B is bounced (RetryNeeded = 1).
     * If Pass A then fails to send (stale state or full TX FIFO), Finish must
     * signal ShouldRequeue = 1 so the bootstrap never stalls permanently. */
    assert(AppleMtpBootstrapSendGateTryBegin(
               &gate, &mt, AppleMtpBootstrapCommandFirmware, 0) == 1);
    assert(AppleMtpBootstrapSendGateTryBegin(
               &gate, &mt, AppleMtpBootstrapCommandFirmware, 0) == 0);
    assert(gate.RetryNeeded == 1);
    AppleMtpBootstrapSendGateFinish(&gate, 0, &requeue);
    assert(gate.InFlight == 0 && gate.RetryNeeded == 0 && requeue == 1);

    /* If state advanced during the unlocked window, CanCommit rejects commit
     * and Finish signals requeue for any bounced pass. */
    assert(AppleMtpBootstrapSendGateTryBegin(
               &gate, &mt, AppleMtpBootstrapCommandFirmware, 0) == 1);
    assert(AppleMtpBootstrapSendGateTryBegin(
               &gate, &mt, AppleMtpBootstrapCommandFirmware, 0) == 0);
    assert(AppleMtpBootstrapCommandSent(
               &mt, AppleMtpBootstrapCommandFirmware) ==
           AppleMtpBootstrapSuccess);
    assert(AppleMtpBootstrapSendGateCanCommit(
               &mt, AppleMtpBootstrapCommandFirmware, 0) == 0);
    AppleMtpBootstrapSendGateFinish(&gate, 0, &requeue);
    assert(gate.InFlight == 0 && gate.RetryNeeded == 0 && requeue == 1);
}

int
main(void)
{
    TestRegistersAndStatus();
    TestDockPacketFraming();
    TestBoundedStreamReassembly();
    TestControlBuildersAndAcks();
    TestControlEventsAndInitBlocks();
    TestFirmwareCommand();
    TestBootstrapStateAndGpio();
    TestBootstrapSendGateRaces();
    TestFirmwareContainer();
    TestHidExtraction();
    TestActuatorBootstrapAndExtraction();
    TestMalformedSubmessages();
    TestCapturedEnableInterfaceAck();
    TestPrebootHandoffValidation();
    TestKeyboardFnTranslation();
    TestKeyboardNewKeyPressDetection();
    TestForceTouchHapticsAndWaveforms();
    puts("AppleMtpHid host tests passed");
    return 0;
}
