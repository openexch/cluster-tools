// SPDX-License-Identifier: Apache-2.0
// Prints golden wire frames encoded by the core engine's OWN generated Java encoders as C++
// initialisers for adapters/sbe/tests/CodecLayoutTest.cpp (run by regen.sh). Field values are
// fixed and distinct per field so a swapped or shifted field cannot pass.

import org.agrona.concurrent.UnsafeBuffer;

public final class GoldenMoney {

    private static void print(final String name, final UnsafeBuffer buf, final int length) {
        final StringBuilder sb = new StringBuilder();
        sb.append("static const std::vector<std::uint8_t> ").append(name).append(" = {");
        for (int i = 0; i < length; i++) {
            if (i % 16 == 0) {
                sb.append("\n    ");
            }
            sb.append(String.format("0x%02x,", buf.getByte(i) & 0xFF));
            if (i % 16 != 15 && i != length - 1) {
                sb.append(' ');
            }
        }
        sb.append("\n};");
        System.out.println(sb);
    }

    private static void money() {
        final UnsafeBuffer buf = new UnsafeBuffer(new byte[1024]);
        final com.openexchange.core.infrastructure.generated.MessageHeaderEncoder header =
                new com.openexchange.core.infrastructure.generated.MessageHeaderEncoder();

        final var register = new com.openexchange.core.infrastructure.generated.RegisterSessionEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .correlationId(0x0102030405060708L)
                .sessionClass(com.openexchange.core.infrastructure.generated.SessionClass.FORWARDER)
                .readerKind((short) 0)
                .resumable(com.openexchange.core.infrastructure.generated.BoolFlag.TRUE)
                .identity(0x1112131415161718L)
                .sourceEpoch(0x2122232425262728L);
        register.channels().clear().dispatch(true).control(true);
        print("JAVA_REGISTER_SESSION", buf, header.encodedLength() + register.encodedLength());

        final var ack = new com.openexchange.core.infrastructure.generated.AdminAckEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .correlationId(0x0102030405060708L)
                .refTemplateId(80)
                .result(com.openexchange.core.infrastructure.generated.AdminResult.DUPLICATE)
                .reason((short) 7)
                .configVersion(9L);
        print("JAVA_ADMIN_ACK", buf, header.encodedLength() + ack.encodedLength());

        final var batch = new com.openexchange.core.infrastructure.generated.MeDispatchBatchEncoder()
                .wrapAndApplyHeader(buf, 0, header);
        final var entries = batch.dispatchesCount(2);
        for (int i = 0; i < 2; i++) {
            entries.next()
                    .dispatchSeq(1000 + i)
                    .commandIdHigh(2000 + i)
                    .commandIdLow(((long) i << 2) | 1)
                    .kind(com.openexchange.core.infrastructure.generated.DispatchKind.CANCEL)
                    .userId(3000 + i)
                    .omsOrderId(4000 + i)
                    .oldOrderId(5000 + i)
                    .marketId(6 + i)
                    .orderType((short) 1)
                    .side((short) i)
                    .price(700_000_000L + i)
                    .quantity(800_000_000L + i)
                    .budget(900_000_000L + i)
                    .timeInForce((short) 2)
                    // v7 tail (entry 80 -> 89 bytes): released-id scope and the expected remaining
                    // the ME subtracts in-window fills from (distinct, non-default values).
                    .releaseScope(com.openexchange.core.infrastructure.generated.ReleaseScope.ORDER)
                    .expectedOldRemaining(1_100_000_000L + i)
                    .executeBeforeUs(1_200_000_000L + i);
        }
        print("JAVA_ME_DISPATCH_BATCH", buf, header.encodedLength() + batch.encodedLength());

        final var end = new com.openexchange.core.infrastructure.generated.PendingDispatchEndEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .correlationId(77L)
                .count(4096)
                .headDispatchSeq(123456789L);
        print("JAVA_PENDING_DISPATCH_END", buf, header.encodedLength() + end.encodedLength());
    }

    // ---- the forwarder's core-side frames ----

    /** One MeDispatch entry's 17 fields in schema order (dispatchSeq first). */
    private static final long[][] E2E = {
        // seq, high, low, kind, user, oms, old, market, type, side, price, qty, budget, tif, scope, eor, execute before
        { 501, 1001, (3 << 2) | 0, 0, 3001, 1001, 0,    7, 0, 1, 700_000_001L, 800_000_001L, 900_000_001L, 1, 0, 0, 1_700_000_010_000_001L },
        { 502, 1002, (5 << 2) | 1, 1, 3002, 1002, 5002, 8, 2, 0, 700_000_002L, 800_000_002L, 0, 0, 0, 0, 0 },
        { 503, 1003, (7 << 2) | 2, 2, 3003, 1003, 5003, 9, 0, 1, 700_000_003L, 800_000_003L, 0, 0, 0, 1_100_000_003L, 0 },
        { 504, 1004, (9 << 2) | 1, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 505, 1005, (11 << 2) | 3, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0 },
    };

    private static void fill(final com.openexchange.core.infrastructure.generated.MeDispatchBatchEncoder.DispatchesEncoder e,
                             final long[] v) {
        e.dispatchSeq(v[0]).commandIdHigh(v[1]).commandIdLow(v[2])
                .kind(com.openexchange.core.infrastructure.generated.DispatchKind.get((short) v[3]))
                .userId(v[4]).omsOrderId(v[5]).oldOrderId(v[6]).marketId((int) v[7])
                .orderType((short) v[8]).side((short) v[9]).price(v[10]).quantity(v[11]).budget(v[12])
                .timeInForce((short) v[13])
                .releaseScope(com.openexchange.core.infrastructure.generated.ReleaseScope.get((short) v[14]))
                .expectedOldRemaining(v[15])
                .executeBeforeUs(v[16]);
    }

    private static void forwarder() {
        final UnsafeBuffer buf = new UnsafeBuffer(new byte[2048]);
        final com.openexchange.core.infrastructure.generated.MessageHeaderEncoder header =
                new com.openexchange.core.infrastructure.generated.MessageHeaderEncoder();

        final var amend = new com.openexchange.core.infrastructure.generated.MeDispatchEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .dispatchSeq(0x0A0B0C0DL).commandIdHigh(2101L).commandIdLow((4L << 2) | 2)
                .kind(com.openexchange.core.infrastructure.generated.DispatchKind.AMEND)
                .userId(2201L).omsOrderId(2101L).oldOrderId(2301L).marketId(24)
                .orderType((short) 2).side((short) 1).price(2501L).quantity(2601L).budget(2701L)
                .timeInForce((short) 0)
                .releaseScope(com.openexchange.core.infrastructure.generated.ReleaseScope.UP_TO)
                .expectedOldRemaining(0x3132333435363738L)
                .executeBeforeUs(0x5152535455565758L);
        print("JAVA_ME_DISPATCH_AMEND_V7", buf, header.encodedLength() + amend.encodedLength());

        final var batch = new com.openexchange.core.infrastructure.generated.MeDispatchBatchEncoder()
                .wrapAndApplyHeader(buf, 0, header);
        final var entries = batch.dispatchesCount(E2E.length);
        for (final long[] v : E2E) {
            fill(entries.next(), v);
        }
        print("JAVA_ME_DISPATCH_BATCH_V7", buf, header.encodedLength() + batch.encodedLength());

        // kind 4 and releaseScope 2 do not exist in the enums: written raw at the encoding offsets.
        final var raw = new com.openexchange.core.infrastructure.generated.MeDispatchBatchEncoder()
                .wrapAndApplyHeader(buf, 0, header);
        final var rawEntries = raw.dispatchesCount(2);
        fill(rawEntries.next(), E2E[0]);
        fill(rawEntries.next(), E2E[3]);
        final int groupStart = header.encodedLength()
                + com.openexchange.core.infrastructure.generated.MeDispatchBatchEncoder.BLOCK_LENGTH + 4;
        final int entryBlock = com.openexchange.core.infrastructure.generated.MeDispatchBatchEncoder.DispatchesEncoder.sbeBlockLength();
        buf.putByte(groupStart + com.openexchange.core.infrastructure.generated.MeDispatchBatchEncoder.DispatchesEncoder.kindEncodingOffset(),
                (byte) 4);
        buf.putByte(groupStart + entryBlock
                + com.openexchange.core.infrastructure.generated.MeDispatchBatchEncoder.DispatchesEncoder.releaseScopeEncodingOffset(),
                (byte) 2);
        print("JAVA_ME_DISPATCH_RAW_ENUMS", buf, header.encodedLength() + raw.encodedLength());

        final var probeEnd = new com.openexchange.core.infrastructure.generated.PendingDispatchEndEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .correlationId(0x6502L).count(0).headDispatchSeq(9999L);
        print("JAVA_PENDING_DISPATCH_END_PROBE", buf, header.encodedLength() + probeEnd.encodedLength());

        final var admission = new com.openexchange.core.infrastructure.generated.AdmissionStateEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .marketId(0)
                .gateState(com.openexchange.core.infrastructure.generated.GateState.SUSPENDED)
                .gateReason(com.openexchange.core.infrastructure.generated.GateReason.BRIDGE_HALT)
                .circuitBreaker(com.openexchange.core.infrastructure.generated.BoolFlag.FALSE)
                .atUs(1_700_000_000_777_000L)
                .logPosition(0x4142434445464748L);
        admission.gateReasons().clear().bridgeHalt(true).meCapacity(true);
        admission.haltedBy(com.openexchange.core.infrastructure.generated.HaltedBy.NONE);
        print("JAVA_ADMISSION_STATE_V7", buf, header.encodedLength() + admission.encodedLength());

        // the three reasons of a start check, on a market an operator halted
        final var halted = new com.openexchange.core.infrastructure.generated.AdmissionStateEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .marketId(3)
                .gateState(com.openexchange.core.infrastructure.generated.GateState.SUSPENDED)
                .gateReason(com.openexchange.core.infrastructure.generated.GateReason.START_CHECK)
                .circuitBreaker(com.openexchange.core.infrastructure.generated.BoolFlag.TRUE)
                .atUs(1_700_000_000_777_001L)
                .logPosition(0x5152535455565758L);
        halted.gateReasons().clear().startCheck(true).coreBehind(true).matchBehind(true);
        halted.haltedBy(com.openexchange.core.infrastructure.generated.HaltedBy.OPERATOR);
        print("JAVA_ADMISSION_STATE_START_CHECK", buf, header.encodedLength() + halted.encodedLength());

        final var applied = new com.openexchange.core.infrastructure.generated.ConfigAppliedEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .kind(com.openexchange.core.infrastructure.generated.ConfigKind.REFERENCE).marketId(3).configVersion(7L)
                .logPosition(0x6162636465666768L);
        print("JAVA_CONFIG_APPLIED_REFERENCE", buf, header.encodedLength() + applied.encodedLength());

        final var priceAck = new com.openexchange.core.infrastructure.generated.ReferencePriceAckEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .correlationId(0x7172737475767778L).accepted(2).refused(1).firstRefusedMarketId(9)
                .firstReason(com.openexchange.core.infrastructure.generated.ReferencePriceRefusal.get((short) 1));
        print("JAVA_REFERENCE_PRICE_ACK", buf, header.encodedLength() + priceAck.encodedLength());

        for (final int checks : new int[] { 0, 2 }) {
            final var state = new com.openexchange.core.infrastructure.generated.StartCheckStateEncoder()
                    .wrapAndApplyHeader(buf, 0, header)
                    .atUs(1_700_000_000_999_000L).logPosition(0x0102030405060708L);
            state.openParts().clear().operatorPass(checks > 0); // the last part, which only the operator passes
            state.olderParts().clear();
            state.checksDropped(com.openexchange.core.infrastructure.generated.BoolFlag.FALSE)
                    .behindCause(com.openexchange.core.infrastructure.generated.CoreBehindCause.NONE)
                    .behindSeq(0L).behindOrderId(0L).behindSinceUs(0L);
            final var rows = state.checksCount(checks);
            for (int i = 0; i < checks; i++) {
                rows.next().term(11L + i).checkTimeUs(1_700_000_000_000_000L + i);
            }
            print("JAVA_START_CHECK_STATE_" + checks, buf, header.encodedLength() + state.encodedLength());
        }

        // every root field set, one check
        final var behind = new com.openexchange.core.infrastructure.generated.StartCheckStateEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .atUs(1_700_000_000_999_000L).logPosition(0x0102030405060708L);
        behind.openParts().clear().match(true).money(true).operatorPass(true);
        behind.olderParts().clear().match(true);
        behind.checksDropped(com.openexchange.core.infrastructure.generated.BoolFlag.TRUE)
                .behindCause(com.openexchange.core.infrastructure.generated.CoreBehindCause.MONEY_AHEAD)
                .behindSeq(77L).behindOrderId(0L).behindSinceUs(1_700_000_000_998_000L);
        behind.checksCount(1).next().term(13L).checkTimeUs(1_700_000_000_000_013L);
        print("JAVA_START_CHECK_STATE_BEHIND", buf, header.encodedLength() + behind.encodedLength());

        final var report = new com.openexchange.core.infrastructure.generated.StartCheckReportEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .correlationId(0x8301L)
                .part(com.openexchange.core.infrastructure.generated.StartCheckPart.MATCH);
        report.checksCount(1).next().term(12L).checkTimeUs(1_700_000_000_000_001L).value(0x1112131415161718L);
        print("JAVA_START_CHECK_REPORT", buf, header.encodedLength() + report.encodedLength());

        final com.openexchange.core.infrastructure.generated.CoreRejectReason[] reasons = {
            com.openexchange.core.infrastructure.generated.CoreRejectReason.INVALID,
            com.openexchange.core.infrastructure.generated.CoreRejectReason.UNREGISTERED_SESSION,
        };
        final String[] names = { "JAVA_ORDER_REJECT_65_INVALID", "JAVA_ORDER_REJECT_65_UNREGISTERED" };
        for (int i = 0; i < 2; i++) {
            final var reject = new com.openexchange.core.infrastructure.generated.OrderRejectEncoder()
                    .wrapAndApplyHeader(buf, 0, header)
                    .correlationId(0x6501L + i).requestIdHigh(0L).requestIdLow(0L).userId(0L).orderId(0L).marketId(0)
                    .refTemplateId(65).reason(reasons[i]).meReason((short) 255).detail(-1L)
                    .rejectedAtUs(1_700_000_000_888_000L);
            print(names[i], buf, header.encodedLength() + reject.encodedLength());
        }

        final var probe = new com.openexchange.core.infrastructure.generated.RequestPendingDispatchEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .correlationId(0x6502L).fromDispatchSeq(777L).maxEntries(0);
        print("JAVA_REQUEST_PENDING_DISPATCH_PROBE", buf, header.encodedLength() + probe.encodedLength());
        final var page = new com.openexchange.core.infrastructure.generated.RequestPendingDispatchEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .correlationId(0x6503L).fromDispatchSeq(778L).maxEntries(4096);
        print("JAVA_REQUEST_PENDING_DISPATCH_PAGE", buf, header.encodedLength() + page.encodedLength());

        // What CoreSessionRegistrar sends for the forwarder: class FORWARDER, dispatch|control, the bound ME
        // epoch as sourceEpoch, round 1 of the registrar's correlation base.
        final var register = new com.openexchange.core.infrastructure.generated.RegisterSessionEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .correlationId(0x5E55_0000_0000L + 1)
                .sessionClass(com.openexchange.core.infrastructure.generated.SessionClass.FORWARDER)
                .readerKind((short) 0)
                .resumable(com.openexchange.core.infrastructure.generated.BoolFlag.TRUE)
                .identity(0x1234567890ABCDEFL)
                .sourceEpoch(0x0A1B2C3D4E5F6071L);
        register.channels().clear().dispatch(true).control(true);
        print("JAVA_REGISTER_SESSION_EPOCH", buf, header.encodedLength() + register.encodedLength());
    }

    /** The bridge's egress decode (17 v7, 110, 114) and control encodes (7, 66). */
    private static void bridge() {
        final UnsafeBuffer buf = new UnsafeBuffer(new byte[1024]);
        final com.openexchange.core.infrastructure.generated.MessageHeaderEncoder header =
                new com.openexchange.core.infrastructure.generated.MessageHeaderEncoder();

        final var report = new com.openexchange.core.infrastructure.generated.FeedPositionReportEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .correlationId(0x0102030405060708L)
                .consumePosition(0x1112131415161718L)
                .lastAppliedTradeId(0x2122232425262728L)
                .journalEnabled(com.openexchange.core.infrastructure.generated.BoolFlag.TRUE)
                .meEpoch(0x3132333435363738L)
                .lastAppliedJournalSeq(0x4142434445464748L)
                .feedHalted(com.openexchange.core.infrastructure.generated.BoolFlag.TRUE)
                .haltReason(com.openexchange.core.infrastructure.generated.FeedHaltReason.SOURCE_SCHEMA)
                .differingDuplicates(0x5152535455565758L)
                .lastDifferingDuplicateSeq(0x6162636465666768L)
                .lastDifferingDuplicateIdentity(0x7172737475767778L)
                .lastComparableJournalSeq(0x3132333435363730L);
        print("JAVA_FEED_POSITION_REPORT_V7", buf, header.encodedLength() + report.encodedLength());
        report.haltReason(com.openexchange.core.infrastructure.generated.FeedHaltReason.CORE_BEHIND);
        print("JAVA_FEED_POSITION_REPORT_CORE_BEHIND", buf, header.encodedLength() + report.encodedLength());

        final var rejected = new com.openexchange.core.infrastructure.generated.SettleRejectedEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .tradeId(0x0102030405060708L)
                .marketId(0x11121314)
                .journalPosition(0x2122232425262728L)
                .reason(com.openexchange.core.infrastructure.generated.SettleRejectReason.FEED_GAP)
                .detail(0x3132333435363738L);
        print("JAVA_SETTLE_REJECTED", buf, header.encodedLength() + rejected.encodedLength());

        final var ack = new com.openexchange.core.infrastructure.generated.AdminAckEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .correlationId(0x0A0B0C0D0E0F1011L)
                .refTemplateId(66)
                .result(com.openexchange.core.infrastructure.generated.AdminResult.REJECTED)
                .reason((short) 4)
                .configVersion(0L);
        print("JAVA_ADMIN_ACK_66", buf, header.encodedLength() + ack.encodedLength());

        final var halt = new com.openexchange.core.infrastructure.generated.FeedHaltEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .correlationId(0x0102030405060708L)
                .reason(com.openexchange.core.infrastructure.generated.FeedHaltReason.GAP)
                .meEpochSeen(0x1112131415161718L)
                .expectedJournalSeq(0x2122232425262728L)
                .seenJournalSeq(0x3132333435363738L)
                .bridgeIdentity(0x4142434445464748L);
        print("JAVA_FEED_HALT", buf, header.encodedLength() + halt.encodedLength());

        final var query = new com.openexchange.core.infrastructure.generated.QueryFeedPositionEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .correlationId(0x5152535455565758L)
                .differingDuplicatesSeen(0x6162636465666768L);
        print("JAVA_QUERY_FEED_POSITION", buf, header.encodedLength() + query.encodedLength());
        query.differingDuplicatesSeen(-1L);
        print("JAVA_QUERY_FEED_POSITION_STATES_NOTHING", buf, header.encodedLength() + query.encodedLength());
        rejected.wrapAndApplyHeader(buf, 0, header)
                .tradeId(0x0102030405060708L)
                .marketId(0x11121314)
                .journalPosition(0x2122232425262728L)
                .reason(com.openexchange.core.infrastructure.generated.SettleRejectReason.LANE_DIFFERS)
                .detail(0x3132333435363738L);
        print("JAVA_SETTLE_REJECTED_LANE_DIFFERS", buf, header.encodedLength() + rejected.encodedLength());
    }

    // The bridge's RegisterSession (BRIDGE, acks|settlements, resumable, identity, sourceEpoch 0),
    // and the two OrderRejects the bridge acts on (6.2 UNREGISTERED_SESSION naming 61; INVALID naming 7).
    private static void bridgeApp() {
        final UnsafeBuffer buf = new UnsafeBuffer(new byte[1024]);
        final com.openexchange.core.infrastructure.generated.MessageHeaderEncoder header =
                new com.openexchange.core.infrastructure.generated.MessageHeaderEncoder();

        final var register = new com.openexchange.core.infrastructure.generated.RegisterSessionEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .correlationId(0x5E5500000001L)
                .sessionClass(com.openexchange.core.infrastructure.generated.SessionClass.BRIDGE)
                .readerKind((short) 0)
                .resumable(com.openexchange.core.infrastructure.generated.BoolFlag.TRUE)
                .identity(0x00000000000000B1L)
                .sourceEpoch(0L);
        register.channels().clear().acks(true).settlements(true);
        print("JAVA_REGISTER_SESSION_BRIDGE", buf, header.encodedLength() + register.encodedLength());

        final var unregistered = new com.openexchange.core.infrastructure.generated.OrderRejectEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .correlationId(0x0102030405060708L)
                .requestIdHigh(0L).requestIdLow(0L).userId(0L).orderId(0L).marketId(0)
                .refTemplateId(61)
                .reason(com.openexchange.core.infrastructure.generated.CoreRejectReason.UNREGISTERED_SESSION)
                .meReason((short) 255)
                .detail(0L)
                .rejectedAtUs(0x1112131415161718L);
        print("JAVA_ORDER_REJECT_61_UNREGISTERED", buf, header.encodedLength() + unregistered.encodedLength());

        final var invalid = new com.openexchange.core.infrastructure.generated.OrderRejectEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .correlationId(0x2122232425262728L)
                .requestIdHigh(0L).requestIdLow(0L).userId(0L).orderId(0L).marketId(0)
                .refTemplateId(7)
                .reason(com.openexchange.core.infrastructure.generated.CoreRejectReason.INVALID)
                .meReason((short) 255)
                .detail(7L)
                .rejectedAtUs(0x3132333435363738L);
        print("JAVA_ORDER_REJECT_7_INVALID", buf, header.encodedLength() + invalid.encodedLength());
    }

    // ---- a market added to a running engine: the command, and the bridge's frame of the ME's record 6 ----
    private static void addMarket() {
        final UnsafeBuffer buf = new UnsafeBuffer(new byte[512]);
        final com.openexchange.core.infrastructure.generated.MessageHeaderEncoder header =
                new com.openexchange.core.infrastructure.generated.MessageHeaderEncoder();
        final var add = new com.openexchange.core.infrastructure.generated.AddMarketEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .correlationId(0x0102030405060708L)
                .genesisId(0x1112131415161718L)
                .expectedConfigVersion(0x21222324L)
                .marketId(6)
                .symbol("SOL-EUR")
                .baseAssetId(6)
                .quoteAssetId(7)
                .tickSize(1_000_001L)
                .minPrice(2_000_002L)
                .maxPrice(3_000_003L)
                .lotSize(4_000_004L)
                .minQuantity(5_000_005L)
                .maxQuantity(6_000_006L)
                .minNotional(7_000_007L)
                .maxNotional(8_000_008L)
                .priceCollarBps(901L)
                .maxOrdersPerSec(902)
                .maxOrdersPerMin(903)
                .maxOpenOrders(904)
                .maxPositionPerMarket(9_000_009L)
                .marketBuySlippageBps(905L)
                .examplePrice(10_000_010L)
                .exampleQuantity(11_000_011L);
        final var assets = add.newAssetsCount(2);
        assets.next().assetId(6).code("SOL").scale((short) 8);
        assets.next().assetId(7).code("EUR").scale((short) 8);
        print("JAVA_CORE_ADD_MARKET", buf, header.encodedLength() + add.encodedLength());

        final var added = new com.openexchange.core.infrastructure.generated.MeMarketAddedEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .egressSeq(0x3132333435363738L)
                .journalSeq(0x0102030405060708L)
                .meEpoch(0x1112131415161718L)
                .configVersion(0x21222324L)
                .marketId(6)
                .symbol("SOL-EUR")
                .minPrice(2_000_002L)
                .maxPrice(3_000_003L)
                .tickSize(1_000_001L);
        print("JAVA_ME_MARKET_ADDED", buf, header.encodedLength() + added.encodedLength());
    }

    // ---- the MarketTick the forwarder must put on the core wire ----
    private static void marketTick() {
        final UnsafeBuffer buf = new UnsafeBuffer(new byte[256]);
        final com.openexchange.core.infrastructure.generated.MessageHeaderEncoder header =
                new com.openexchange.core.infrastructure.generated.MessageHeaderEncoder();
        final var tick = new com.openexchange.core.infrastructure.generated.MarketTickEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .marketId(3)
                .bookVersion(0x0102030405060708L)
                .bestBid(1_499_000_001L)
                .bestAsk(1_500_000_002L)
                .lastTradePrice(1_499_500_003L)
                .lastTradeId(0x1112131415161718L)
                .meEpoch(0x2122232425262728L);
        print("JAVA_MARKET_TICK_V7", buf, header.encodedLength() + tick.encodedLength());
    }

    // ---- a paused and a closed core: the state it tells, its gate, and how it refuses ----
    private static void pausedCore() {
        final UnsafeBuffer buf = new UnsafeBuffer(new byte[1024]);
        final com.openexchange.core.infrastructure.generated.MessageHeaderEncoder header =
                new com.openexchange.core.infrastructure.generated.MessageHeaderEncoder();

        final String[] names = {"OPEN", "HELD", "SEALED"};
        for (int i = 0; i < names.length; i++) {
            buf.setMemory(0, buf.capacity(), (byte) 0);
            final var state = new com.openexchange.core.infrastructure.generated.ExchangeHoldStateEncoder()
                    .wrapAndApplyHeader(buf, 0, header)
                    .correlationId(i == 1 ? 0L : 0x0102030405060708L)
                    .state(com.openexchange.core.infrastructure.generated.ExchangeState.get((short) i))
                    .restoreId(i == 0 ? "" : "pause-0001")
                    .lastLiftedRestoreId(i == 0 ? "pause-0001" : "")
                    .successorBranch(i == 2 ? "branch-0002" : "")
                    .heldAtUs(i == 0 ? 0L : 0x1112131415161718L)
                    .heldLogPosition(i == 0 ? 0L : 0x2122232425262728L)
                    .heldMoneySeq(i == 0 ? 0L : 0x3132333435363738L)
                    .sealedAtUs(i == 2 ? 0x4142434445464748L : 0L)
                    .sealedLogPosition(i == 2 ? 0x5152535455565758L : 0L)
                    .sealedMoneySeq(i == 2 ? 0x6162636465666768L : 0L)
                    .moneySeq(0x6162636465666768L)
                    .feedCursor(0x7172737475767778L)
                    .pendingCommands(i == 1 ? 3 : 0)
                    .pendingReleases(i == 1 ? 2 : 0);
            state.missing().clear().commands(i == 1).releases(i == 1);
            state.acceptedMissing().clear();
            state.asOfLogPosition(0x0A0B0C0D0E0F1011L);
            print("JAVA_EXCHANGE_HOLD_STATE_" + names[i], buf, header.encodedLength() + state.encodedLength());
        }

        final com.openexchange.core.infrastructure.generated.GateReason[] reasons = {
                com.openexchange.core.infrastructure.generated.GateReason.EXCHANGE_HELD,
                com.openexchange.core.infrastructure.generated.GateReason.EXCHANGE_SEALED,
                com.openexchange.core.infrastructure.generated.GateReason.CANCELS_ONLY};
        for (final var reason : reasons) {
            final var gate = new com.openexchange.core.infrastructure.generated.AdmissionStateEncoder()
                    .wrapAndApplyHeader(buf, 0, header)
                    .marketId(0)
                    .gateState(com.openexchange.core.infrastructure.generated.GateState.SUSPENDED)
                    .gateReason(reason)
                    .circuitBreaker(com.openexchange.core.infrastructure.generated.BoolFlag.FALSE)
                    .atUs(0x1112131415161718L)
                    .logPosition(0x2122232425262728L);
            gate.gateReasons().clear()
                    .exchangeHeld(reason == reasons[0]).exchangeSealed(reason == reasons[1]).cancelsOnly(reason == reasons[2]);
            gate.haltedBy(com.openexchange.core.infrastructure.generated.HaltedBy.NONE);
            print("JAVA_ADMISSION_STATE_" + reason.name(), buf, header.encodedLength() + gate.encodedLength());
        }

        final var refused = new com.openexchange.core.infrastructure.generated.OrderRejectEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .correlationId(0x2122232425262728L)
                .requestIdHigh(0L).requestIdLow(0L).userId(0L).orderId(0L).marketId(0)
                .refTemplateId(74)
                .reason(com.openexchange.core.infrastructure.generated.CoreRejectReason.EXCHANGE_HELD)
                .meReason((short) 255)
                .detail(0L)
                .rejectedAtUs(0x3132333435363738L);
        print("JAVA_ORDER_REJECT_EXCHANGE_HELD", buf, header.encodedLength() + refused.encodedLength());

        final var ack = new com.openexchange.core.infrastructure.generated.AdminAckEncoder()
                .wrapAndApplyHeader(buf, 0, header)
                .correlationId(0x0A0B0C0D0E0F1011L)
                .refTemplateId(66)
                .result(com.openexchange.core.infrastructure.generated.AdminResult.REJECTED)
                .reason(com.openexchange.core.infrastructure.generated.CoreRejectReason.EXCHANGE_SEALED.value())
                .configVersion(0L);
        print("JAVA_ADMIN_ACK_66_EXCHANGE_SEALED", buf, header.encodedLength() + ack.encodedLength());
    }

    public static void main(final String[] args) {
        money();
        forwarder();
        bridge();
        bridgeApp();
        marketTick();
        addMarket();
        pausedCore();
    }
}
