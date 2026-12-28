// SPDX-License-Identifier: Apache-2.0
// The core half of the T1 driver. A single-file Java program run against the core
// jar (java -cp core-cluster.jar ItCoreDriver.java ...): the core and ME jars each bundle their own Aeron
// and never share one classpath, so the driver is split into this core driver and
// ItMeDriver.java.
//
//   genesis <aeronDir> <ingress> <genesisId> <users> <meLedger>
//       ADMIN CoreConfig 1 at behaviour 5 (the genesis ADOPT, genesisId); CoreLimitsSet, as many open orders as an ME
//       with <meLedger> allows; ADMIN OPEN GLOBAL, retried for up to 60 s until ct-bridge has fed the ME's FRESH record;
//       TOOL deposits (USD) for users 1..N. A forwarder and the bridge must be running: the core refuses the OPEN with
//       NO_MATCHING while one of them is not registered.
//   load <aeronDir> <ingress> <seconds> <perSecond> <users> <orderTag>
//       GATEWAY RegisterSession, then non-crossing LIMIT GTC BUY CreateOrders (they all rest at the ME) at the rate;
//       prints "LOAD sent=N rejects=R".
//   pending <aeronDir> <ingress> <outFile>
//       the tap: a FORWARDER session registered with dispatch (sourceEpoch = the bound epoch), RequestPendingDispatch
//       pages of 4096 from 0 until a short page; writes "seq idHigh idLow kind" per pending dispatch; prints
//       "PENDING count=N head=H".
//   capture <aeronDir> <ingress> <outDir> <seconds> <sourceEpoch>
//       (O-F5, T1-G): the tap of `pending` (a FORWARDER session registered with dispatch, sourceEpoch =
//       the bound epoch) that sends NO request and records every BROADCAST MeDispatch / MeDispatchBatch entry for <seconds>
//       into <outDir>/dispatch.map, one line "dispatchSeq commandIdHigh commandIdLow kind receiveMs" (receiveMs = this
//       JVM's wall clock at the egress poll that delivered it) in arrival order. The broadcast is emitted at mint (
//       Dense), so the map is taken WHILE the commands are pending. Prints "CAPTURE armed sourceEpoch=E" once
//       registered, then "CAPTURE count=N firstSeq=F lastSeq=L"; exit 0 when the seqs are dense over [F, L], exit 1 at a
//       gap ("CAPTURE GAP ..."; a non-dense map is not joined). A seq seen twice is counted and kept once.
//   events <aeronDir> <ingress> <outFile> <seconds>
//       T1-G (the reject reason by name: `t1-core dump --orders` prints none): a GATEWAY session (orders
//       channel) records every BROADCAST OrderEvent for <seconds> (0 = until SIGTERM), one flushed line
//       "orderId userId eventKind status reason meReason receiveMs" (enum names, UNKNOWN_<raw> for a value the schema
//       does not name). Prints "EVENTS armed" once registered, "EVENTS count=N" at the end.
//   place <aeronDir> <ingress> <user> <tag> [market [price [side [nowait]]]]
//       one LIMIT GTC order of <user>, BUY when no side is given (GATEWAY session; <tag> makes its ids unique); prints
//       "ORDER <orderId>". With "nowait" it does not wait for an ack: prints "SENT" unless the core refused at once.
//   hold <aeronDir> <ingress> <id>
//       ADMIN ExchangeHold; prints "HOLD state=... pendingCommands=... moneySeq=..." (ExchangeHoldState).
//   seal <aeronDir> <ingress> <id> <branch> <seconds>
//       waits until the paused core misses nothing ("DRAINED ..."), then ADMIN ExchangeSeal ("SEAL ...").
//   forwarder <aeronDir> <ingress>
//       a stand-in for ct-forwarder where no match engine runs (app/bridge/it): one registered FORWARDER session
//       (T1_TAP_KEY) that drains its egress and sends nothing, until it is killed. Without a registered forwarder the core
//       closes order entry with NO_MATCHING after 5 s. Prints "FORWARDER registered"; after a lost session
//       "FORWARDER lost" and it registers again.
//   shell <aeronDir> <ingress> <genesisId>
//       one GATEWAY session (acks, orders) that stays open and reads commands from stdin, one per line, prices and
//       quantities in 8 decimals fixed point:
//         order <tag> <user> <BUY|SELL> <type> <timeInForce> <price> <quantity> <stopPrice>
//             prints "ANSWER <tag> ACK <orderId> <ms>" or "ANSWER <tag> REJECT <reason> <ms>"
//         tick <tag> <bookVersion> <bestBid> <bestAsk>
//             one MarketTick of market 1 from a FORWARDER session of its own (T1_TAP_KEY), closed at once; "ANSWER <tag> SENT <ms>",
//             the time just before that session closes
//       every BROADCAST OrderEvent: "EVENT <orderId> <userId> <eventKind> <status> <reason> <meReason> <filledQty>
//       <remainingQty> <holdRemaining> <lastPrice> <lastQty> <ms>". Prints "SHELL armed" first; ends at the end of stdin.
//   names
//       No cluster: the events naming on the raw values 200 (unnamed by EventKind, OrderStatus and
//       CoreRejectReason: get() throws) and 255 (the uint8 null value: NULL_VAL), plus one named value. Prints one
//       "NAMES <enum> <raw> -> <name>" line each, then "NAMES PASS" (exit 0) or "NAMES FAIL: unnamed raw not printed as
//       UNKNOWN_<raw>" (exit 1).
//
// Credentials come from the environment: T1_ADMIN_KEY, T1_TOOL_KEY, T1_GATEWAY_KEY, T1_TAP_KEY
// (keyId:CLASS:secretHex). Exit 0 = done, 1 = the step failed (a message says why).

import com.openexchange.core.domain.Asset;
import com.openexchange.core.domain.FixedPoint;
import com.openexchange.core.domain.Market;
import com.openexchange.core.infrastructure.generated.AdminAckDecoder;
import com.openexchange.core.infrastructure.generated.BoolFlag;
import com.openexchange.core.infrastructure.generated.CoreConfigEncoder;
import com.openexchange.core.infrastructure.generated.CoreLimitsSetEncoder;
import com.openexchange.core.infrastructure.generated.CoreRejectReason;
import com.openexchange.core.infrastructure.generated.CreateOrderEncoder;
import com.openexchange.core.infrastructure.generated.DepositEncoder;
import com.openexchange.core.infrastructure.generated.EventKind;
import com.openexchange.core.infrastructure.generated.ExchangeHoldAction;
import com.openexchange.core.infrastructure.generated.ExchangeHoldEncoder;
import com.openexchange.core.infrastructure.generated.ExchangeHoldStateDecoder;
import com.openexchange.core.infrastructure.generated.ExchangeSealEncoder;
import com.openexchange.core.infrastructure.generated.GateReason;
import com.openexchange.core.infrastructure.generated.GateState;
import com.openexchange.core.infrastructure.generated.MarketTickEncoder;
import com.openexchange.core.infrastructure.generated.MeDispatchBatchDecoder;
import com.openexchange.core.infrastructure.generated.MeDispatchDecoder;
import com.openexchange.core.infrastructure.generated.MessageHeaderDecoder;
import com.openexchange.core.infrastructure.generated.MessageHeaderEncoder;
import com.openexchange.core.infrastructure.generated.OrderAckDecoder;
import com.openexchange.core.infrastructure.generated.OrderEntryGateEncoder;
import com.openexchange.core.infrastructure.generated.OrderEventBatchDecoder;
import com.openexchange.core.infrastructure.generated.OrderEventDecoder;
import com.openexchange.core.infrastructure.generated.OrderStatus;
import com.openexchange.core.infrastructure.generated.OrderRejectDecoder;
import com.openexchange.core.infrastructure.generated.OrderType;
import com.openexchange.core.infrastructure.generated.PendingDispatchEndDecoder;
import com.openexchange.core.infrastructure.generated.RegisterSessionEncoder;
import com.openexchange.core.infrastructure.generated.RequestExchangeHoldEncoder;
import com.openexchange.core.infrastructure.generated.RequestPendingDispatchEncoder;
import com.openexchange.core.infrastructure.generated.SessionClass;
import com.openexchange.core.infrastructure.generated.Side;
import com.openexchange.core.infrastructure.generated.TimeInForce;
import com.openexchange.cluster.auth.ClusterCredentials;
import io.aeron.cluster.client.AeronCluster;
import io.aeron.cluster.client.EgressListener;
import io.aeron.logbuffer.Header;
import org.agrona.DirectBuffer;
import org.agrona.concurrent.UnsafeBuffer;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.io.PrintWriter;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.BitSet;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.TimeUnit;
import java.util.function.Supplier;

public final class ItCoreDriver {

    private static final long ONE = FixedPoint.fromDouble(1.0);
    private static final long TIMEOUT_MS = 30_000;

    /** One cluster session with an egress capture. */
    static final class Session implements EgressListener, AutoCloseable {
        final AeronCluster client;
        final List<byte[]> frames = new ArrayList<>();
        final UnsafeBuffer out = new UnsafeBuffer(new byte[8192]);
        final MessageHeaderEncoder header = new MessageHeaderEncoder();
        long lastKeepAlive = System.currentTimeMillis();

        Session(final String aeronDir, final String ingress, final String keyEnv) throws InterruptedException {
            final String spec = System.getenv(keyEnv);
            if (spec == null) {
                throw new IllegalStateException(keyEnv + " is not set");
            }
            final ClusterCredentials credentials = ClusterCredentials.fromSpec(spec);
            AeronCluster c = null;
            RuntimeException last = null;
            final long deadline = System.currentTimeMillis() + 60_000;
            while (c == null && System.currentTimeMillis() < deadline) {
                try {
                    c = AeronCluster.connect(new AeronCluster.Context()
                            .credentialsSupplier(credentials.sessionSupplier())
                            .egressListener(this)
                            .egressChannel("aeron:udp?endpoint=" + System.getenv().getOrDefault("T1_LOCAL_HOST", "localhost") + ":0")
                            .ingressChannel("aeron:udp?term-length=4m|mtu=8192")
                            .aeronDirectoryName(aeronDir)
                            .ingressEndpoints(ingress)
                            .messageTimeoutNs(TimeUnit.SECONDS.toNanos(5)));
                } catch (final RuntimeException e) {
                    last = e;
                    Thread.sleep(500);
                }
            }
            if (c == null) {
                throw new IllegalStateException("could not connect with " + keyEnv, last);
            }
            client = c;
        }

        public void onMessage(final long sessionId, final long timestamp, final DirectBuffer buffer, final int offset,
                              final int length, final Header h) {
            final byte[] b = new byte[length];
            buffer.getBytes(offset, b);
            frames.add(b);
        }

        void poll() {
            client.pollEgress();
            final long now = System.currentTimeMillis();
            if (now - lastKeepAlive >= 500) {
                client.sendKeepAlive();
                lastKeepAlive = now;
            }
        }

        void offer(final int length) {
            final long deadline = System.currentTimeMillis() + TIMEOUT_MS;
            while (System.currentTimeMillis() < deadline) {
                if (client.offer(out, 0, length) > 0) {
                    return;
                }
                poll();
                Thread.onSpinWait();
            }
            throw new IllegalStateException("offer not accepted within " + TIMEOUT_MS + " ms");
        }

        /**
         * Waits for an AdminAck naming refTemplateId and correlationId; returns its result code and its reason (
         * C6: a refused OPEN names why, e.g. FEED_HALTED, ME_LANE_INACTIVE, HALT_HOLDER_PENDING).
         */
        Ack awaitAck(final int refTemplateId, final long correlationId) {
            final MessageHeaderDecoder h = new MessageHeaderDecoder();
            final AdminAckDecoder ack = new AdminAckDecoder();
            final long deadline = System.currentTimeMillis() + TIMEOUT_MS;
            int seen = 0;
            while (System.currentTimeMillis() < deadline) {
                for (; seen < frames.size(); seen++) {
                    final UnsafeBuffer b = new UnsafeBuffer(frames.get(seen));
                    h.wrap(b, 0);
                    if (h.templateId() == AdminAckDecoder.TEMPLATE_ID) {
                        ack.wrapAndApplyHeader(b, 0, h);
                        if (ack.refTemplateId() == refTemplateId && ack.correlationId() == correlationId) {
                            return new Ack(ack.resultRaw(), ack.reason());
                        }
                    }
                }
                poll();
                Thread.onSpinWait();
            }
            throw new IllegalStateException("no AdminAck for template " + refTemplateId + " corr " + correlationId);
        }

        void register(final long correlationId, final SessionClass cls, final boolean dispatch, final long sourceEpoch) {
            final RegisterSessionEncoder e = new RegisterSessionEncoder().wrapAndApplyHeader(out, 0, header)
                    .correlationId(correlationId).sessionClass(cls).readerKind((short) 0).resumable(BoolFlag.TRUE)
                    .identity(0x71000 + correlationId).sourceEpoch(sourceEpoch);
            e.channels().clear().acks(true).orders(!dispatch).dispatch(dispatch).control(true);
            offer(MessageHeaderEncoder.ENCODED_LENGTH + e.encodedLength());
            final int result = awaitAck(80, correlationId).result();
            if (result != 0 && result != 1) {
                throw new IllegalStateException("RegisterSession " + cls + " refused (result " + result + ")");
            }
        }

        @Override
        public void close() {
            client.close();
        }
    }

    private static void genesis(final String aeronDir, final String ingress, final long genesisId,
                                final int users, final long meLedger) throws Exception {
        try (Session admin = new Session(aeronDir, ingress, "T1_ADMIN_KEY")) {
            { // the genesis record: behaviour 5 ADOPTed directly on the virgin ledger
                final long v = 1;
                final long corr = 0x7000 + v;
                final CoreConfigEncoder e = new CoreConfigEncoder().wrapAndApplyHeader(admin.out, 0, admin.header)
                        .correlationId(corr).configVersion(v).behaviorVersion(5).genesisId(genesisId)
                        .maxWireVersion(15); // money v15: the wire ceiling of this build
                final CoreConfigEncoder.MarketsEncoder m = e.marketsCount(Market.ALL.length);
                for (final Market d : Market.ALL) {
                    m.next().marketId(d.marketId()).symbol(d.symbol()).baseAssetId(d.baseAsset().id())
                            .quoteAssetId(d.quoteAsset().id()).tickSize(1_000_000L).minPrice(1_000_000L)
                            .maxPrice(10_000_000_000L).lotSize(1); // the price bands ItMeDriver gives the ME
                }
                final CoreConfigEncoder.AssetsEncoder a = e.assetsCount(Asset.values().length);
                for (final Asset d : Asset.values()) {
                    a.next().assetId(d.id()).code(d.name()).scale((short) 8);
                }
                admin.offer(MessageHeaderEncoder.ENCODED_LENGTH + e.encodedLength());
                final int result = admin.awaitAck(70, corr).result();
                System.out.println("CoreConfig " + v + " result " + result);
                if (result != 3) { // ADOPTED
                    throw new IllegalStateException("CoreConfig " + v + " refused");
                }
            }
            { // the core takes no OPEN and no deposit before its limits are recorded, and no OPEN with room for as many open
                // orders as 80 % of the ME's command ledger: its gate closes at that mark
                final long corr = 0x7100;
                final CoreLimitsSetEncoder e = new CoreLimitsSetEncoder().wrapAndApplyHeader(admin.out, 0, admin.header)
                        .correlationId(corr).configVersion(1).orderRequestTtlMs(60_000L).moneyRequestTtlMs(900_000L)
                        .orderEventRingCapacity(65_536).maxRememberedRequests(1_000_000).maxUsers(20_000)
                        .maxOpenOrders((int) ((4 * meLedger - 1) / 5));
                admin.offer(MessageHeaderEncoder.ENCODED_LENGTH + e.encodedLength());
                final int result = admin.awaitAck(77, corr).result();
                if (result != 0) {
                    throw new IllegalStateException("CoreLimitsSet refused (result " + result + ")");
                }
            }
            boolean opened = false;
            Ack last = null;
            for (long corr = 0xAE00; !opened && corr < 0xAE00 + 600; corr++) {
                final OrderEntryGateEncoder g = new OrderEntryGateEncoder().wrapAndApplyHeader(admin.out, 0, admin.header)
                        .correlationId(corr).marketId(0).state(GateState.OPEN).reason(GateReason.ADMIN);
                admin.offer(MessageHeaderEncoder.ENCODED_LENGTH + g.encodedLength());
                last = admin.awaitAck(73, corr);
                opened = last.result() == 0 || last.result() == 1;
                if (!opened) {
                    Thread.sleep(100);
                }
            }
            if (!opened) {
                // C6: the last refusal's reason by name; the early tries are 41 ME_LANE_INACTIVE
                // (unbound), a latched core answers 40 FEED_HALTED (the refusal)
                throw new IllegalStateException("ADMIN OPEN GLOBAL never accepted: last reason " + last.reason() + " "
                        + adminReasonName(last.reason()));
            }
            System.out.println("GLOBAL OPEN (bound through the bridge)");
        }
        try (Session tool = new Session(aeronDir, ingress, "T1_TOOL_KEY")) {
            for (int u = 1; u <= users; u++) {
                final DepositEncoder e = new DepositEncoder().wrapAndApplyHeader(tool.out, 0, tool.header)
                        .correlationId(0x9000 + u).userId(u).assetId(Asset.USD.id()).amount(1_000_000_000L * ONE)
                        .requestIdHigh(0xD0D0).requestIdLow(u);
                tool.offer(MessageHeaderEncoder.ENCODED_LENGTH + e.encodedLength());
            }
            final long until = System.currentTimeMillis() + 2_000;
            while (System.currentTimeMillis() < until) {
                tool.poll();
                Thread.sleep(5);
            }
            System.out.println("DEPOSITED users=" + users);
        }
    }

    private static void load(final String aeronDir, final String ingress, final int seconds, final int perSecond,
                             final int users, final long tag, final TimeInForce tif) throws Exception {
        try (Session gw = new Session(aeronDir, ingress, "T1_GATEWAY_KEY")) {
            gw.register(0x8100 + tag, SessionClass.GATEWAY, false, 0);
            final long total = (long) seconds * perSecond;
            final long start = System.nanoTime();
            final long intervalNs = 1_000_000_000L / perSecond;
            for (long i = 0; i < total; i++) {
                final long due = start + i * intervalNs;
                while (System.nanoTime() < due) {
                    gw.poll();
                }
                final long user = 1 + (i % users);
                final long price = (1_000 + (i % 500)) * ONE / 100; // 10.00 .. 14.99, all BUY: nothing crosses
                final CreateOrderEncoder e = new CreateOrderEncoder().wrapAndApplyHeader(gw.out, 0, gw.header)
                        .correlationId(i).userId(user).clientOrderIdHigh(tag).clientOrderIdLow(i + 1)
                        .requestIdHigh(0xC000 + tag).requestIdLow(i + 1).marketId(1).side(Side.BUY)
                        .orderType(OrderType.LIMIT).timeInForce(tif).price(price).quantity(ONE).budget(0)
                        .stopPrice(0).trailingDelta(0).displayQty(0).expiresAtUs(0);
                gw.offer(MessageHeaderEncoder.ENCODED_LENGTH + e.encodedLength());
            }
            final long until = System.currentTimeMillis() + 1_000;
            while (System.currentTimeMillis() < until) {
                gw.poll();
                Thread.sleep(2);
            }
            final MessageHeaderDecoder h = new MessageHeaderDecoder();
            int accepted = 0;
            int rejects = 0;
            final OrderRejectDecoder r = new OrderRejectDecoder();
            for (final byte[] f : gw.frames) {
                final UnsafeBuffer b = new UnsafeBuffer(f);
                h.wrap(b, 0);
                if (h.templateId() == OrderRejectDecoder.TEMPLATE_ID) {
                    r.wrapAndApplyHeader(b, 0, h);
                    if (rejects < 5) {
                        System.out.println("REJECT ref=" + r.refTemplateId() + " reason=" + r.reasonRaw() + " detail=" + r.detail());
                    }
                    rejects++;
                } else if (h.templateId() == OrderAckDecoder.TEMPLATE_ID) {
                    accepted++;
                }
            }
            System.out.println("LOAD sent=" + total + " rejects=" + rejects + " accepted=" + accepted);
        }
    }

    private static void place(final String aeronDir, final String ingress, final long user, final long tag, final int market,
                              final long price, final Side side, final boolean wait) throws Exception {
        try (Session gw = new Session(aeronDir, ingress, "T1_GATEWAY_KEY")) {
            gw.register(0x8500 + tag, SessionClass.GATEWAY, false, 0);
            gw.frames.clear();
            final long corr = 0x51AC0000L + tag;
            final CreateOrderEncoder e = new CreateOrderEncoder().wrapAndApplyHeader(gw.out, 0, gw.header)
                    .correlationId(corr).userId(user).clientOrderIdHigh(0x51AC).clientOrderIdLow(tag)
                    .requestIdHigh(0x51AC).requestIdLow(tag).marketId(market).side(side)
                    .orderType(OrderType.LIMIT).timeInForce(TimeInForce.GTC).price(price).quantity(ONE).budget(0)
                    .stopPrice(0).trailingDelta(0).displayQty(0).expiresAtUs(0);
            gw.offer(MessageHeaderEncoder.ENCODED_LENGTH + e.encodedLength());
            if (!wait) { // the match engine is not asked yet: only the core's own refusal would come now
                final long until = System.currentTimeMillis() + 500;
                while (System.currentTimeMillis() < until) {
                    gw.poll();
                    Thread.sleep(2);
                }
            }
            final MessageHeaderDecoder h = new MessageHeaderDecoder();
            final OrderAckDecoder ack = new OrderAckDecoder();
            final OrderRejectDecoder reject = new OrderRejectDecoder();
            final long deadline = System.currentTimeMillis() + TIMEOUT_MS;
            int seen = 0;
            while (System.currentTimeMillis() < deadline) {
                gw.poll();
                for (; seen < gw.frames.size(); seen++) {
                    final UnsafeBuffer b = new UnsafeBuffer(gw.frames.get(seen));
                    h.wrap(b, 0);
                    if (h.templateId() == OrderAckDecoder.TEMPLATE_ID && ack.wrapAndApplyHeader(b, 0, h).correlationId() == corr) {
                        System.out.println("ORDER " + ack.orderId());
                        return;
                    }
                    if (h.templateId() == OrderRejectDecoder.TEMPLATE_ID && reject.wrapAndApplyHeader(b, 0, h).correlationId() == corr) {
                        throw new IllegalStateException("the order was refused: reason " + reject.reasonRaw());
                    }
                }
                if (!wait) {
                    System.out.println("SENT");
                    return;
                }
                Thread.sleep(2);
            }
            throw new IllegalStateException("no answer to the order");
        }
    }

    private static ExchangeHoldStateDecoder holdState(final Session admin, final long correlationId) throws Exception {
        final RequestExchangeHoldEncoder q = new RequestExchangeHoldEncoder().wrapAndApplyHeader(admin.out, 0, admin.header)
                .correlationId(correlationId);
        admin.offer(MessageHeaderEncoder.ENCODED_LENGTH + q.encodedLength());
        final MessageHeaderDecoder h = new MessageHeaderDecoder();
        final ExchangeHoldStateDecoder state = new ExchangeHoldStateDecoder();
        final long deadline = System.currentTimeMillis() + TIMEOUT_MS;
        int seen = 0;
        while (System.currentTimeMillis() < deadline) {
            admin.poll();
            for (; seen < admin.frames.size(); seen++) {
                final UnsafeBuffer b = new UnsafeBuffer(admin.frames.get(seen));
                h.wrap(b, 0);
                if (h.templateId() == ExchangeHoldStateDecoder.TEMPLATE_ID
                        && state.wrapAndApplyHeader(b, 0, h).correlationId() == correlationId) {
                    return state;
                }
            }
            Thread.sleep(2);
        }
        throw new IllegalStateException("no ExchangeHoldState");
    }

    private static void print(final String what, final ExchangeHoldStateDecoder s) {
        System.out.println(what + " state=" + s.state() + " pendingCommands=" + s.pendingCommands() + " pendingReleases="
                + s.pendingReleases() + " missing=" + s.missing().getRaw() + " heldMoneySeq=" + s.heldMoneySeq() + " moneySeq="
                + s.moneySeq() + " feedCursor=" + s.feedCursor());
    }

    /** Pauses the core, then prints its state. */
    private static void hold(final String aeronDir, final String ingress, final String id) throws Exception {
        try (Session admin = new Session(aeronDir, ingress, "T1_ADMIN_KEY")) {
            final ExchangeHoldEncoder e = new ExchangeHoldEncoder().wrapAndApplyHeader(admin.out, 0, admin.header)
                    .correlationId(0xB001).action(ExchangeHoldAction.HOLD).restoreId(id);
            admin.offer(MessageHeaderEncoder.ENCODED_LENGTH + e.encodedLength());
            final Ack ack = admin.awaitAck(ExchangeHoldEncoder.TEMPLATE_ID, 0xB001);
            if (ack.result() != 0) {
                throw new IllegalStateException("the hold was refused: " + adminReasonName(ack.reason()));
            }
            print("HOLD", holdState(admin, 0xB100));
        }
    }

    /** Waits until nothing is missing in the paused core (at most `seconds`), then closes it for good. */
    private static void seal(final String aeronDir, final String ingress, final String id, final String branch,
                             final int seconds) throws Exception {
        try (Session admin = new Session(aeronDir, ingress, "T1_ADMIN_KEY")) {
            final long until = System.currentTimeMillis() + 1000L * seconds;
            long corr = 0xB200;
            ExchangeHoldStateDecoder s = holdState(admin, corr);
            while (s.missing().getRaw() != 0 && System.currentTimeMillis() < until) {
                Thread.sleep(100);
                s = holdState(admin, ++corr);
            }
            print("DRAINED", s);
            if (s.missing().getRaw() != 0) {
                throw new IllegalStateException("the paused core still misses " + s.missing().getRaw());
            }
            final ExchangeSealEncoder e = new ExchangeSealEncoder().wrapAndApplyHeader(admin.out, 0, admin.header)
                    .correlationId(0xB002).restoreId(id).successorBranch(branch).expectedMoneySeq(s.moneySeq());
            e.acceptedMissing().clear();
            admin.offer(MessageHeaderEncoder.ENCODED_LENGTH + e.encodedLength());
            final Ack ack = admin.awaitAck(ExchangeSealEncoder.TEMPLATE_ID, 0xB002);
            if (ack.result() != 0) {
                throw new IllegalStateException("the seal was refused: " + adminReasonName(ack.reason()));
            }
            print("SEAL", holdState(admin, ++corr));
        }
    }

    private static void pending(final String aeronDir, final String ingress, final Path outFile, final long sourceEpoch)
            throws Exception {
        try (Session tap = new Session(aeronDir, ingress, "T1_TAP_KEY")) {
            tap.register(0x8200, SessionClass.FORWARDER, true, sourceEpoch);
            final MessageHeaderDecoder h = new MessageHeaderDecoder();
            final List<long[]> pending = new ArrayList<>();
            long from = 0;
            long head = 0;
            for (long corr = 0x6500; ; corr++) {
                tap.frames.clear();
                final RequestPendingDispatchEncoder e = new RequestPendingDispatchEncoder().wrapAndApplyHeader(tap.out, 0, tap.header)
                        .correlationId(corr).fromDispatchSeq(from).maxEntries(4096);
                tap.offer(MessageHeaderEncoder.ENCODED_LENGTH + e.encodedLength());
                final long deadline = System.currentTimeMillis() + TIMEOUT_MS;
                int count = -1;
                final List<long[]> page = new ArrayList<>();
                int seen = 0;
                while (count < 0 && System.currentTimeMillis() < deadline) {
                    tap.poll();
                    for (; seen < tap.frames.size(); seen++) {
                        final UnsafeBuffer b = new UnsafeBuffer(tap.frames.get(seen));
                        h.wrap(b, 0);
                        switch (h.templateId()) {
                            case MeDispatchDecoder.TEMPLATE_ID: {
                                final MeDispatchDecoder d = new MeDispatchDecoder().wrapAndApplyHeader(b, 0, h);
                                page.add(new long[] {d.dispatchSeq(), d.commandIdHigh(), d.commandIdLow(), d.kindRaw()});
                                break;
                            }
                            case MeDispatchBatchDecoder.TEMPLATE_ID:
                                for (final MeDispatchBatchDecoder.DispatchesDecoder d : new MeDispatchBatchDecoder()
                                        .wrapAndApplyHeader(b, 0, h).dispatches()) {
                                    page.add(new long[] {d.dispatchSeq(), d.commandIdHigh(), d.commandIdLow(), d.kindRaw()});
                                }
                                break;
                            case PendingDispatchEndDecoder.TEMPLATE_ID: {
                                final PendingDispatchEndDecoder end = new PendingDispatchEndDecoder().wrapAndApplyHeader(b, 0, h);
                                if (end.correlationId() == corr) {
                                    count = end.count();
                                    head = end.headDispatchSeq();
                                }
                                break;
                            }
                            default:
                                break;
                        }
                    }
                }
                if (count < 0) {
                    throw new IllegalStateException("no PendingDispatchEnd for " + corr);
                }
                // the reply is the last `count` entries before the end (live broadcasts may precede it)
                final List<long[]> reply = page.subList(page.size() - count, page.size());
                pending.addAll(reply);
                if (count < 4096) {
                    break;
                }
                from = reply.get(reply.size() - 1)[0];
            }
            try (PrintWriter w = new PrintWriter(Files.newBufferedWriter(outFile))) {
                for (final long[] p : pending) {
                    w.println(p[0] + " " + p[1] + " " + p[2] + " " + p[3]);
                }
            }
            System.out.println("PENDING count=" + pending.size() + " head=" + head);
        }
    }

    private static void capture(final String aeronDir, final String ingress, final Path outDir, final int seconds,
                                final long sourceEpoch) throws Exception {
        if (seconds < 1) {
            throw new IllegalArgumentException("capture <seconds> must be >= 1, got " + seconds);
        }
        Files.createDirectories(outDir);
        final Path map = outDir.resolve("dispatch.map");
        try (Session tap = new Session(aeronDir, ingress, "T1_TAP_KEY");
             PrintWriter w = new PrintWriter(Files.newBufferedWriter(map))) {
            tap.register(0x8300, SessionClass.FORWARDER, true, sourceEpoch);
            System.out.println("CAPTURE armed sourceEpoch=" + sourceEpoch);
            System.out.flush();
            final MessageHeaderDecoder h = new MessageHeaderDecoder();
            final MeDispatchDecoder one = new MeDispatchDecoder();
            final MeDispatchBatchDecoder batch = new MeDispatchBatchDecoder();
            final BitSet seen = new BitSet();
            long first = Long.MAX_VALUE;
            long last = Long.MIN_VALUE;
            long count = 0;
            long repeats = 0;
            // the register reply and everything before it is not a broadcast of the window
            tap.frames.clear();
            final long until = System.currentTimeMillis() + 1000L * seconds;
            while (System.currentTimeMillis() < until) {
                tap.poll();
                final long receiveMs = System.currentTimeMillis();
                for (final byte[] f : tap.frames) {
                    final UnsafeBuffer b = new UnsafeBuffer(f);
                    h.wrap(b, 0);
                    final List<long[]> entries = new ArrayList<>();
                    if (h.templateId() == MeDispatchDecoder.TEMPLATE_ID) {
                        one.wrapAndApplyHeader(b, 0, h);
                        entries.add(new long[] {one.dispatchSeq(), one.commandIdHigh(), one.commandIdLow(), one.kindRaw()});
                    } else if (h.templateId() == MeDispatchBatchDecoder.TEMPLATE_ID) {
                        for (final MeDispatchBatchDecoder.DispatchesDecoder d : batch.wrapAndApplyHeader(b, 0, h).dispatches()) {
                            entries.add(new long[] {d.dispatchSeq(), d.commandIdHigh(), d.commandIdLow(), d.kindRaw()});
                        }
                    }
                    for (final long[] e : entries) {
                        if (e[0] < 1 || e[0] > Integer.MAX_VALUE) {
                            throw new IllegalStateException("dispatchSeq " + e[0] + " outside 1.." + Integer.MAX_VALUE);
                        }
                        if (seen.get((int) e[0])) {
                            repeats++;
                            continue;
                        }
                        seen.set((int) e[0]);
                        w.println(e[0] + " " + e[1] + " " + e[2] + " " + e[3] + " " + receiveMs);
                        count++;
                        first = Math.min(first, e[0]);
                        last = Math.max(last, e[0]);
                    }
                }
                tap.frames.clear();
                Thread.sleep(1);
            }
            w.flush();
            if (count == 0) {
                System.out.println("CAPTURE count=0 firstSeq=- lastSeq=- repeats=" + repeats);
                return;
            }
            final int gap = seen.nextClearBit((int) first);
            System.out.println("CAPTURE count=" + count + " firstSeq=" + first + " lastSeq=" + last + " repeats=" + repeats);
            if (gap <= last) {
                final int resume = seen.nextSetBit(gap);
                System.out.println("CAPTURE GAP after seq " + (gap - 1) + " next " + resume + " (missing " + (resume - gap)
                        + "): the map is not dense");
                System.exit(1);
            }
        }
    }

    // The SBE-generated get() maps only the null value to NULL_VAL and THROWS
    // IllegalArgumentException for any other value the schema does not name; both print UNKNOWN_<raw>, the recorder lives.
    /** An AdminAck's result and reason byte (C6). */
    record Ack(int result, int reason) {
    }

    /**
     * An AdminAck reason by name. The domain vocabulary first (the core's own names), then the money-schema enum,
     * else UNKNOWN_<raw>.
     */
    static String adminReasonName(final int raw) {
        for (final com.openexchange.core.domain.CoreRejectReason r : com.openexchange.core.domain.CoreRejectReason.values()) {
            if (r.code() == raw) {
                return r.name();
            }
        }
        return nameOf(() -> CoreRejectReason.get((short) raw), raw);
    }

    private static String nameOf(final Supplier<Enum<?>> of, final int raw) {
        final Enum<?> e;
        try {
            e = of.get();
        } catch (final IllegalArgumentException unnamed) {
            return "UNKNOWN_" + raw;
        }
        return e == null || "NULL_VAL".equals(e.name()) ? "UNKNOWN_" + raw : e.name();
    }

    private static void forwarder(final String aeronDir, final String ingress) throws Exception {
        for (long n = 0; ; n++) {
            try (Session s = new Session(aeronDir, ingress, "T1_TAP_KEY")) {
                s.register(0x8800 + n, SessionClass.FORWARDER, true, 0);
                System.out.println("FORWARDER registered");
                while (!s.client.isClosed()) {
                    s.poll();
                    if (s.frames.isEmpty()) {
                        Thread.sleep(1);
                    }
                    s.frames.clear();
                }
            }
            System.out.println("FORWARDER lost");
        }
    }

    private static void names() {
        final short[] raws = {200, 255};
        boolean ok = true;
        for (final short raw : raws) {
            final String[] got = {nameOf(() -> EventKind.get(raw), raw), nameOf(() -> OrderStatus.get(raw), raw),
                nameOf(() -> CoreRejectReason.get(raw), raw)};
            final String[] enums = {"EventKind", "OrderStatus", "CoreRejectReason"};
            for (int i = 0; i < got.length; i++) {
                System.out.println("NAMES " + enums[i] + " " + raw + " -> " + got[i]);
                ok &= ("UNKNOWN_" + raw).equals(got[i]);
            }
        }
        final String named = nameOf(() -> EventKind.get(EventKind.HOLD_CHANGED.value()), EventKind.HOLD_CHANGED.value());
        System.out.println("NAMES EventKind " + EventKind.HOLD_CHANGED.value() + " -> " + named);
        ok &= "HOLD_CHANGED".equals(named);
        if (!ok) {
            System.out.println("NAMES FAIL: unnamed raw not printed as UNKNOWN_<raw>");
            System.exit(1);
        }
        System.out.println("NAMES PASS");
    }

    private static void events(final String aeronDir, final String ingress, final Path outFile, final int seconds)
            throws Exception {
        try (Session gw = new Session(aeronDir, ingress, "T1_GATEWAY_KEY");
             PrintWriter w = new PrintWriter(Files.newBufferedWriter(outFile), true)) {
            gw.register(0x8400, SessionClass.GATEWAY, false, 0);
            gw.frames.clear();
            System.out.println("EVENTS armed");
            System.out.flush();
            final MessageHeaderDecoder h = new MessageHeaderDecoder();
            final OrderEventDecoder d = new OrderEventDecoder();
            final OrderEventBatchDecoder batch = new OrderEventBatchDecoder();
            long count = 0;
            final long until = seconds == 0 ? Long.MAX_VALUE : System.currentTimeMillis() + 1000L * seconds;
            while (System.currentTimeMillis() < until) {
                gw.poll();
                final long receiveMs = System.currentTimeMillis();
                for (final byte[] f : gw.frames) {
                    final UnsafeBuffer b = new UnsafeBuffer(f);
                    h.wrap(b, 0);
                    // Under load the core coalesces OrderEvents into OrderEventBatch (SessionEgressQueue); read both.
                    if (h.templateId() == OrderEventDecoder.TEMPLATE_ID) {
                        d.wrapAndApplyHeader(b, 0, h);
                        w.println(d.orderId() + " " + d.userId() + " " + nameOf(() -> EventKind.get(d.eventKindRaw()), d.eventKindRaw()) + " "
                                + nameOf(() -> OrderStatus.get(d.statusRaw()), d.statusRaw()) + " "
                                + nameOf(() -> CoreRejectReason.get(d.reasonRaw()), d.reasonRaw()) + " " + d.meReason() + " " + receiveMs);
                        count++;
                    } else if (h.templateId() == OrderEventBatchDecoder.TEMPLATE_ID) {
                        for (final OrderEventBatchDecoder.EventsDecoder e : batch.wrapAndApplyHeader(b, 0, h).events()) {
                            w.println(e.orderId() + " " + e.userId() + " " + nameOf(() -> EventKind.get(e.eventKindRaw()), e.eventKindRaw()) + " "
                                    + nameOf(() -> OrderStatus.get(e.statusRaw()), e.statusRaw()) + " "
                                    + nameOf(() -> CoreRejectReason.get(e.reasonRaw()), e.reasonRaw()) + " " + e.meReason() + " " + receiveMs);
                            count++;
                        }
                    }
                }
                gw.frames.clear();
                Thread.sleep(2);
            }
            System.out.println("EVENTS count=" + count);
        }
    }

    private static void shell(final String aeronDir, final String ingress, final long genesisId) throws Exception {
        try (Session gw = new Session(aeronDir, ingress, "T1_GATEWAY_KEY")) {
            gw.register(0x8600, SessionClass.GATEWAY, false, 0);
            gw.frames.clear();
            say("SHELL armed");
            final BufferedReader in = new BufferedReader(new InputStreamReader(System.in));
            final Map<Long, String> tags = new HashMap<>();
            final long base = System.currentTimeMillis() << 16;
            long corr = base;
            while (true) {
                gw.poll();
                shellFrames(gw, tags);
                if (!in.ready()) {
                    // the end of stdin is not "ready": the runner ends the shell with a line of its own
                    Thread.sleep(1);
                    continue;
                }
                final String line = in.readLine();
                if (line == null || line.equals("quit")) {
                    return;
                }
                final String[] a = line.trim().split(" +");
                switch (a[0]) {
                    case "order": {
                        final long k = ++corr;
                        tags.put(k, a[1]);
                        final CreateOrderEncoder e = new CreateOrderEncoder().wrapAndApplyHeader(gw.out, 0, gw.header)
                                .correlationId(k).userId(Long.parseLong(a[2])).clientOrderIdHigh(base).clientOrderIdLow(k)
                                .requestIdHigh(base).requestIdLow(k).marketId(1).side(Side.valueOf(a[3]))
                                .orderType(OrderType.valueOf(a[4])).timeInForce(TimeInForce.valueOf(a[5]))
                                .price(Long.parseLong(a[6])).quantity(Long.parseLong(a[7])).budget(0)
                                .stopPrice(Long.parseLong(a[8])).trailingDelta(0).displayQty(0).expiresAtUs(0);
                        gw.offer(MessageHeaderEncoder.ENCODED_LENGTH + e.encodedLength());
                        break;
                    }
                    case "tick": {
                        final long sentMs;
                        try (Session f = new Session(aeronDir, ingress, "T1_TAP_KEY")) {
                            f.register(0x8700, SessionClass.FORWARDER, true, genesisId);
                            final MarketTickEncoder e = new MarketTickEncoder().wrapAndApplyHeader(f.out, 0, f.header)
                                    .marketId(1).bookVersion(Long.parseLong(a[2])).bestBid(Long.parseLong(a[3]))
                                    .bestAsk(Long.parseLong(a[4])).lastTradePrice(0).lastTradeId(0).meEpoch(genesisId);
                            f.offer(MessageHeaderEncoder.ENCODED_LENGTH + e.encodedLength());
                            sentMs = System.currentTimeMillis();
                        }
                        say("ANSWER " + a[1] + " SENT " + sentMs);
                        break;
                    }
                    default:
                        throw new IllegalArgumentException("shell: " + line);
                }
            }
        }
    }

    private static void shellFrames(final Session gw, final Map<Long, String> tags) {
        final long ms = System.currentTimeMillis();
        final MessageHeaderDecoder h = new MessageHeaderDecoder();
        for (final byte[] f : gw.frames) {
            final UnsafeBuffer b = new UnsafeBuffer(f);
            h.wrap(b, 0);
            switch (h.templateId()) {
                case OrderAckDecoder.TEMPLATE_ID: {
                    final OrderAckDecoder d = new OrderAckDecoder().wrapAndApplyHeader(b, 0, h);
                    say("ANSWER " + tags.get(d.correlationId()) + " ACK " + d.orderId() + " " + ms);
                    break;
                }
                case OrderRejectDecoder.TEMPLATE_ID: {
                    final OrderRejectDecoder d = new OrderRejectDecoder().wrapAndApplyHeader(b, 0, h);
                    say("ANSWER " + tags.get(d.correlationId()) + " REJECT " + adminReasonName(d.reasonRaw()) + " " + ms);
                    break;
                }
                case OrderEventDecoder.TEMPLATE_ID: {
                    final OrderEventDecoder d = new OrderEventDecoder().wrapAndApplyHeader(b, 0, h);
                    say("EVENT " + d.orderId() + " " + d.userId() + " " + nameOf(() -> EventKind.get(d.eventKindRaw()), d.eventKindRaw())
                            + " " + nameOf(() -> OrderStatus.get(d.statusRaw()), d.statusRaw()) + " " + adminReasonName(d.reasonRaw())
                            + " " + d.meReason() + " " + d.filledQty() + " " + d.remainingQty() + " " + d.holdRemaining()
                            + " " + d.lastPrice() + " " + d.lastQty() + " " + ms);
                    break;
                }
                case OrderEventBatchDecoder.TEMPLATE_ID:
                    for (final OrderEventBatchDecoder.EventsDecoder d : new OrderEventBatchDecoder().wrapAndApplyHeader(b, 0, h).events()) {
                        say("EVENT " + d.orderId() + " " + d.userId() + " " + nameOf(() -> EventKind.get(d.eventKindRaw()), d.eventKindRaw())
                                + " " + nameOf(() -> OrderStatus.get(d.statusRaw()), d.statusRaw()) + " " + adminReasonName(d.reasonRaw())
                                + " " + d.meReason() + " " + d.filledQty() + " " + d.remainingQty() + " " + d.holdRemaining()
                                + " " + d.lastPrice() + " " + d.lastQty() + " " + ms);
                    }
                    break;
                default:
                    break;
            }
        }
        gw.frames.clear();
    }

    private static void say(final String line) {
        System.out.println(line);
        System.out.flush();
    }

    public static void main(final String[] args) throws Exception {
        try {
            switch (args[0]) {
                case "genesis":
                    genesis(args[1], args[2], Long.decode(args[3]), Integer.parseInt(args[4]), Long.parseLong(args[5]));
                    break;
                case "load":
                    load(args[1], args[2], Integer.parseInt(args[3]), Integer.parseInt(args[4]), Integer.parseInt(args[5]),
                            Long.parseLong(args[6]), args.length > 7 ? TimeInForce.valueOf(args[7]) : TimeInForce.GTC);
                    break;
                case "pending":
                    pending(args[1], args[2], Path.of(args[3]), Long.decode(args[4]));
                    break;
                case "capture":
                    if (args.length != 6) {
                        throw new IllegalArgumentException("capture <aeronDir> <ingress> <outDir> <seconds> <sourceEpoch>");
                    }
                    capture(args[1], args[2], Path.of(args[3]), Integer.parseInt(args[4]), Long.decode(args[5]));
                    break;
                case "events":
                    if (args.length != 5) {
                        throw new IllegalArgumentException("events <aeronDir> <ingress> <outFile> <seconds>");
                    }
                    events(args[1], args[2], Path.of(args[3]), Integer.parseInt(args[4]));
                    break;
                case "place":
                    if (args.length < 5 || args.length > 9) {
                        throw new IllegalArgumentException("place <aeronDir> <ingress> <user> <tag> [market [price [side [nowait]]]]");
                    }
                    place(args[1], args[2], Long.parseLong(args[3]), Long.parseLong(args[4]),
                            args.length > 5 ? Integer.parseInt(args[5]) : 1,
                            args.length > 6 ? Long.parseLong(args[6]) : 10 * ONE,
                            args.length > 7 ? Side.valueOf(args[7]) : Side.BUY, args.length < 9);
                    break;
                case "hold":
                    hold(args[1], args[2], args[3]);
                    break;
                case "seal":
                    seal(args[1], args[2], args[3], args[4], Integer.parseInt(args[5]));
                    break;
                case "forwarder":
                    forwarder(args[1], args[2]);
                    break;
                case "shell":
                    shell(args[1], args[2], Long.decode(args[3]));
                    break;
                case "names":
                    names();
                    break;
                default:
                    throw new IllegalArgumentException("unknown command " + args[0]);
            }
        } catch (final Exception e) {
            System.out.println("DRIVER FAIL " + e);
            e.printStackTrace(System.out);
            System.exit(1);
        }
        System.exit(0);
    }
}
