// SPDX-License-Identifier: Apache-2.0
// Test harness only: an ME-journal-shaped archive for the C++ archive
// integration run. A MediaDriver and an Archive on control stream 4010 (local 4011), 1 MiB segment
// files, and a stdin control protocol, one command per line, one answer line per command:
//   RECORD [channel]         recorded exclusive publication on stream 4001 (default aeron:ipc?term-length=64k; the
//                            ME writer names its recordings: |alias=mej.v1.s<first journalSeq>.g<genesis id>)
//                            -> RECORDING <id>
//   APPEND <file>...         each file offered as ONE message -> APPENDED <count> <position>
//   HEX <bytes>              one message from hex -> APPENDED 1 <position>
//   SYNTH <from> <count> <epoch>  trade frames patched from java-trade.bin: journalSeq @8, meEpoch @16,
//                            egressSeq @24 (64 * seq), tradeId @32 (seq) -> SYNTHED <count> <position>
//   PAD <n>                  appendPadding(n): shifts later frame boundaries -> PADDED <position>
//   STOP                     closes the publication: the recording stops -> STOPPED <id> <stopPosition>
//   EMPTY                    a recording started and stopped with no byte -> EMPTY <id>
//   PURGE <position>         purgeSegments of the current recording -> PURGED <id> <newStart>
//   HOLD_REPLAY              a live replay of the current recording held by this JVM -> HELD <replaySessionId>
//   RELEASE_REPLAY           stops it -> RELEASED
//   AUTH                     the session counters of the reader authority (FIXTURE_ARCHIVE_AUTH=journal)
//                            -> AUTH readers=<n> rejected=<n> denied=<n> stopReplayDenied=<n>
//   QUIT                     -> BYE, then exits
// An answer of ERROR <message> means the command failed. Every write waits until the archive has
// recorded it, so the C++ side never races the recording.
//
// With FIXTURE_ARCHIVE_AUTH=journal in the environment the archive enforces the rules of the ME settlement journal
// archive (match ArchiveAuthority.journal): the fixture's own client is the owner (a random in-JVM credential, any
// request); a remote session must present the cluster-kit Archive hello and proof
// of a GATEWAY key of the table below that is named as a reader (key 11 only; key 12 is a GATEWAY key that is not
// named, key 13 a BRIDGE key), else it is rejected at connect; a reader may send READ_ACTIONS only, StopReplay and
// every mutation answer UNAUTHORISED_ACTION. Unset: Aeron's default (everyone, everything).
//
// Usage: java -cp aeron-all-1.54.3.jar JournalArchiveFixture <aeron-dir> <archive-dir> <control-port>
//            <fixture-dir> [<max-concurrent-replays>] [<control-host>]
import io.aeron.Aeron;
import io.aeron.ExclusivePublication;
import io.aeron.Subscription;
import io.aeron.archive.Archive;
import io.aeron.archive.ArchiveThreadingMode;
import io.aeron.archive.client.AeronArchive;
import io.aeron.archive.codecs.ArchiveIdRequestDecoder;
import io.aeron.archive.codecs.BoundedReplayRequestDecoder;
import io.aeron.archive.codecs.FindLastMatchingRecordingRequestDecoder;
import io.aeron.archive.codecs.KeepAliveRequestDecoder;
import io.aeron.archive.codecs.ListRecordingRequestDecoder;
import io.aeron.archive.codecs.ListRecordingSubscriptionsRequestDecoder;
import io.aeron.archive.codecs.ListRecordingsForUriRequestDecoder;
import io.aeron.archive.codecs.ListRecordingsRequestDecoder;
import io.aeron.archive.codecs.MaxRecordedPositionRequestDecoder;
import io.aeron.archive.codecs.MessageHeaderDecoder;
import io.aeron.archive.codecs.RecordingPositionRequestDecoder;
import io.aeron.archive.codecs.ReplayRequestDecoder;
import io.aeron.archive.codecs.ReplayTokenRequestDecoder;
import io.aeron.archive.codecs.StartPositionRequestDecoder;
import io.aeron.archive.codecs.StopPositionRequestDecoder;
import io.aeron.archive.codecs.StopReplayRequestDecoder;
import io.aeron.archive.status.RecordingPos;
import io.aeron.driver.MediaDriver;
import io.aeron.security.AuthorisationService;
import io.aeron.security.Authenticator;
import io.aeron.security.CredentialsSupplier;
import io.aeron.security.SessionProxy;
import io.aeron.driver.ThreadingMode;
import org.agrona.concurrent.SleepingMillisIdleStrategy;
import org.agrona.concurrent.UnsafeBuffer;
import org.agrona.concurrent.status.CountersReader;

import java.io.BufferedReader;
import java.io.File;
import java.io.InputStreamReader;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.SecureRandom;
import java.util.Arrays;
import java.util.HashMap;
import java.util.Map;
import java.util.concurrent.atomic.AtomicLong;

public class JournalArchiveFixture {
    static final int JOURNAL_STREAM = 4001;
    static final long ARCHIVE_ID_BASE = 7_000;

    static MediaDriver driver;
    static Archive archive;
    static AeronArchive client;
    static Aeron aeron;
    static ExclusivePublication publication;
    static long recordingId = -1;
    static long archiveId;
    static byte[] tradeTemplate;
    static Subscription heldSubscription;
    static long heldReplay = -1;

    public static void main(String[] args) throws Exception {
        final String aeronDir = args[0];
        final File archiveDir = new File(args[1]);
        final int port = Integer.parseInt(args[2]);
        tradeTemplate = Files.readAllBytes(Path.of(args[3], "java-trade.bin"));
        final int maxReplays = args.length > 4 ? Integer.parseInt(args[4]) : 20;
        final String host = args.length > 5 ? args[5] : "127.0.0.1";
        archiveId = ARCHIVE_ID_BASE + port;
        final boolean auth = "journal".equals(System.getenv("FIXTURE_ARCHIVE_AUTH"));
        driver = MediaDriver.launch(new MediaDriver.Context()
                .aeronDirectoryName(aeronDir).dirDeleteOnStart(true).dirDeleteOnShutdown(true)
                .threadingMode(ThreadingMode.SHARED).sharedIdleStrategy(new SleepingMillisIdleStrategy(1)));
        final Archive.Context archiveContext = new Archive.Context();
        if (auth) {
            archiveContext.authenticatorSupplier(() -> GATE).authorisationServiceSupplier(() -> ROWS);
        }
        archive = Archive.launch(archiveContext
                .aeronDirectoryName(aeronDir).archiveDir(archiveDir).deleteArchiveOnStart(true)
                .archiveId(archiveId)
                .controlChannel("aeron:udp?endpoint=" + host + ":" + port)
                .controlStreamId(4010).localControlStreamId(4011)
                .replicationChannel("aeron:udp?endpoint=127.0.0.1:0")
                .recordingEventsEnabled(false).threadingMode(ArchiveThreadingMode.SHARED)
                .idleStrategySupplier(() -> new SleepingMillisIdleStrategy(1))
                .segmentFileLength(1024 * 1024).maxConcurrentReplays(maxReplays)
                .fileSyncLevel(0).catalogFileSyncLevel(0));
        aeron = Aeron.connect(new Aeron.Context().aeronDirectoryName(aeronDir));
        client = AeronArchive.connect(new AeronArchive.Context().aeron(aeron)
                .controlRequestChannel("aeron:ipc").controlRequestStreamId(4011)
                .controlResponseChannel("aeron:ipc")
                .credentialsSupplier(new CredentialsSupplier() {
                    public byte[] encodedCredentials() {
                        return OWNER.clone();
                    }

                    public byte[] onChallenge(final byte[] challenge) {
                        return new byte[0];
                    }
                }));
        System.out.println("READY " + archiveId);
        System.out.flush();
        final BufferedReader in = new BufferedReader(new InputStreamReader(System.in));
        String line;
        while ((line = in.readLine()) != null) {
            final String[] cmd = line.trim().split("\\s+");
            if (cmd.length == 0 || cmd[0].isEmpty()) {
                continue;
            }
            String answer;
            try {
                answer = handle(cmd);
            } catch (final Exception e) {
                answer = "ERROR " + e.getClass().getSimpleName() + ": " + e.getMessage();
            }
            System.out.println(answer);
            System.out.flush();
            if ("BYE".equals(answer)) {
                break;
            }
        }
        if (null != publication) {
            publication.close();
        }
        client.close();
        aeron.close();
        archive.close();
        driver.close();
    }

    static String handle(final String[] cmd) throws Exception {
        switch (cmd[0]) {
            case "RECORD":
                return "RECORDING " + record(cmd.length > 1 ? cmd[1] : "aeron:ipc?term-length=64k");
            case "APPEND": {
                for (int i = 1; i < cmd.length; i++) {
                    offer(Files.readAllBytes(Path.of(cmd[i])));
                }
                return "APPENDED " + (cmd.length - 1) + " " + awaitRecorded();
            }
            case "HEX": {
                offer(hex(cmd[1]));
                return "APPENDED 1 " + awaitRecorded();
            }
            case "SYNTH": {
                final long from = Long.parseLong(cmd[1]);
                final long count = Long.parseLong(cmd[2]);
                final long epoch = Long.parseLong(cmd[3]);
                final UnsafeBuffer frame = new UnsafeBuffer(tradeTemplate.clone());
                for (long seq = from; seq < from + count; seq++) {
                    frame.putLong(8, seq, ByteOrder.LITTLE_ENDIAN);
                    frame.putLong(16, epoch, ByteOrder.LITTLE_ENDIAN);
                    frame.putLong(24, 64 * seq, ByteOrder.LITTLE_ENDIAN);
                    frame.putLong(32, seq, ByteOrder.LITTLE_ENDIAN);
                    offer(frame, tradeTemplate.length);
                }
                return "SYNTHED " + count + " " + awaitRecorded();
            }
            case "PAD": {
                final int n = Integer.parseInt(cmd[1]);
                long result;
                while ((result = publication.appendPadding(n)) < 0) {
                    if (result == ExclusivePublication.CLOSED || result == ExclusivePublication.MAX_POSITION_EXCEEDED) {
                        throw new IllegalStateException("appendPadding: " + result);
                    }
                    Thread.onSpinWait();
                }
                return "PADDED " + awaitRecorded();
            }
            case "STOP": {
                final long id = recordingId;
                publication.close();
                publication = null;
                long stop;
                final long deadline = System.nanoTime() + 10_000_000_000L;
                while ((stop = client.getStopPosition(id)) == AeronArchive.NULL_POSITION) {
                    if (System.nanoTime() > deadline) {
                        throw new IllegalStateException("recording " + id + " did not stop");
                    }
                    Thread.sleep(1);
                }
                return "STOPPED " + id + " " + stop;
            }
            case "EMPTY": {
                record("aeron:ipc?term-length=64k");
                final String stopped = handle(new String[]{"STOP"});
                return "EMPTY " + stopped.split(" ")[1];
            }
            case "PURGE": {
                final long position = Long.parseLong(cmd[1]);
                client.purgeSegments(recordingId, position);
                return "PURGED " + recordingId + " " + client.getStartPosition(recordingId);
            }
            case "HOLD_REPLAY": {
                heldSubscription = aeron.addSubscription("aeron:ipc", 9999);
                heldReplay = client.startReplay(recordingId, 0, Long.MAX_VALUE, "aeron:ipc", 9999);
                final long deadline = System.nanoTime() + 10_000_000_000L;
                while (!heldSubscription.isConnected()) {
                    if (System.nanoTime() > deadline) {
                        throw new IllegalStateException("held replay never connected");
                    }
                    Thread.sleep(1);
                }
                return "HELD " + heldReplay;
            }
            case "RELEASE_REPLAY": {
                client.stopReplay(heldReplay);
                heldSubscription.close();
                heldReplay = -1;
                return "RELEASED";
            }
            case "AUTH":
                return "AUTH readers=" + readers.get() + " rejected=" + rejected.get() + " denied=" + denied.get()
                        + " stopReplayDenied=" + stopReplayDenied.get();
            case "QUIT":
                return "BYE";
            default:
                throw new IllegalArgumentException("unknown command " + cmd[0]);
        }
    }

    static long record(final String channel) throws Exception {
        if (null != publication) {
            throw new IllegalStateException("a recording is already open");
        }
        publication = client.addRecordedExclusivePublication(channel, JOURNAL_STREAM);
        final CountersReader counters = aeron.countersReader();
        final long deadline = System.nanoTime() + 10_000_000_000L;
        int counterId;
        while ((counterId = RecordingPos.findCounterIdBySession(counters, publication.sessionId(), archiveId))
                == CountersReader.NULL_COUNTER_ID) {
            if (System.nanoTime() > deadline) {
                throw new IllegalStateException("recording never started");
            }
            Thread.sleep(1);
        }
        recordingId = RecordingPos.getRecordingId(counters, counterId);
        return recordingId;
    }

    static void offer(final byte[] bytes) {
        offer(new UnsafeBuffer(bytes), bytes.length);
    }

    static void offer(final UnsafeBuffer buffer, final int length) {
        long result;
        while ((result = publication.offer(buffer, 0, length)) < 0) {
            if (result == ExclusivePublication.CLOSED || result == ExclusivePublication.MAX_POSITION_EXCEEDED) {
                throw new IllegalStateException("offer: " + result);
            }
            Thread.onSpinWait();
        }
    }

    static long awaitRecorded() throws Exception {
        final long target = publication.position();
        final CountersReader counters = aeron.countersReader();
        final int counterId = RecordingPos.findCounterIdByRecording(counters, recordingId, archiveId);
        final long deadline = System.nanoTime() + 60_000_000_000L;
        while (counters.getCounterValue(counterId) < target) {
            if (System.nanoTime() > deadline) {
                throw new IllegalStateException("recording did not reach " + target);
            }
            Thread.sleep(1);
        }
        return target;
    }

    static byte[] hex(final String text) {
        final byte[] out = new byte[text.length() / 2];
        for (int i = 0; i < out.length; i++) {
            out[i] = (byte)Integer.parseInt(text.substring(2 * i, 2 * i + 2), 16);
        }
        return out;
    }

    // ---- the reader authority (FIXTURE_ARCHIVE_AUTH=journal), the rules of match ArchiveAuthority.journal

    static final int GATEWAY = 1;
    static final int CREDENTIAL_LENGTH = 38;
    /** keyId -> {class, secret}: the ME key table of this fixture. */
    static final Map<Integer, Object[]> KEYS = Map.of(
            11, new Object[]{GATEWAY, hex("c1".repeat(32))},
            12, new Object[]{GATEWAY, hex("c2".repeat(32))},
            13, new Object[]{3, hex("c3".repeat(32))});
    /** SETTLEMENT_JOURNAL_READER_KEY_IDS. */
    static final int[] READER_KEY_IDS = {11};
    static final int[] READ_ACTIONS = {
        ArchiveIdRequestDecoder.TEMPLATE_ID, KeepAliveRequestDecoder.TEMPLATE_ID, ReplayRequestDecoder.TEMPLATE_ID,
        BoundedReplayRequestDecoder.TEMPLATE_ID, ReplayTokenRequestDecoder.TEMPLATE_ID,
        ListRecordingsRequestDecoder.TEMPLATE_ID, ListRecordingsForUriRequestDecoder.TEMPLATE_ID,
        ListRecordingRequestDecoder.TEMPLATE_ID, ListRecordingSubscriptionsRequestDecoder.TEMPLATE_ID,
        FindLastMatchingRecordingRequestDecoder.TEMPLATE_ID, RecordingPositionRequestDecoder.TEMPLATE_ID,
        StartPositionRequestDecoder.TEMPLATE_ID, StopPositionRequestDecoder.TEMPLATE_ID,
        MaxRecordedPositionRequestDecoder.TEMPLATE_ID,
    };
    static final byte[] OWNER = new byte[32];
    static final byte[] OWNER_PRINCIPAL = {0, 'o', 'w', 'n', 'e', 'r'};
    static final byte[] REJECT = {};
    static final AtomicLong readers = new AtomicLong();
    static final AtomicLong rejected = new AtomicLong();
    static final AtomicLong denied = new AtomicLong();
    static final AtomicLong stopReplayDenied = new AtomicLong();

    static {
        new SecureRandom().nextBytes(OWNER);
    }

    /** The reader principal of a credential, or REJECT: a GATEWAY key of the table, named as a reader. */
    static byte[] judge(final byte[] c) {
        if (c == null || c.length != 6 || c[0] != 2) {
            return REJECT;
        }
        final int sessionClass = c[1] & 0xFF;
        final int keyId = (c[2] & 0xFF) | (c[3] & 0xFF) << 8 | (c[4] & 0xFF) << 16 | (c[5] & 0xFF) << 24;
        final Object[] key = KEYS.get(keyId);
        if (key == null || (int)key[0] != sessionClass || sessionClass != GATEWAY
                || Arrays.stream(READER_KEY_IDS).noneMatch(id -> id == keyId)) {
            return REJECT;
        }
        return new byte[]{1, (byte)sessionClass, c[2], c[3], c[4], c[5]};
    }

    static final Authenticator GATE = new Authenticator() {
        final Map<Long, byte[]> pending = new HashMap<>();

        final Map<Long, byte[]> proofs = new HashMap<>();
        final SecureRandom random = new SecureRandom();

        public void onConnectRequest(final long sessionId, final byte[] credentials, final long nowMs) {
            proofs.remove(sessionId);
            pending.put(sessionId, Arrays.equals(credentials, OWNER) ? OWNER_PRINCIPAL : judge(credentials));
        }

        public void onChallengeResponse(final long sessionId, final byte[] credentials, final long nowMs) {
            final byte[] expected = proofs.remove(sessionId);
            if (expected == null || !java.security.MessageDigest.isEqual(expected, credentials)) {
                pending.put(sessionId, REJECT);
            }
        }

        public void onConnectedSession(final SessionProxy proxy, final long nowMs) {
            final byte[] principal = pending.get(proxy.sessionId());
            if (principal == null || principal == REJECT || principal == OWNER_PRINCIPAL) {
                finish(proxy);
                return;
            }
            final byte[] nonce = new byte[32];
            random.nextBytes(nonce);
            final byte[] challenge = java.nio.ByteBuffer.allocate(54).order(ByteOrder.LITTLE_ENDIAN)
                    .put("OE-ARCH2".getBytes(java.nio.charset.StandardCharsets.US_ASCII))
                    .put((byte)2).put(principal, 1, 5).putLong(proxy.sessionId()).put(nonce).array();
            final int id = java.nio.ByteBuffer.wrap(principal).order(ByteOrder.LITTLE_ENDIAN).getInt(2);
            try {
                final var mac = javax.crypto.Mac.getInstance("HmacSHA256");
                mac.init(new javax.crypto.spec.SecretKeySpec((byte[])KEYS.get(id)[1], "HmacSHA256"));
                if (proxy.challenge(challenge)) {
                    proofs.put(proxy.sessionId(), mac.doFinal(challenge));
                }
            } catch (java.security.GeneralSecurityException e) {
                throw new AssertionError(e);
            }
        }

        private void finish(final SessionProxy proxy) {
            final byte[] principal = pending.get(proxy.sessionId());
            if (principal == null || principal == REJECT) {
                pending.remove(proxy.sessionId());
                rejected.incrementAndGet();
                proxy.reject();
            } else if (proxy.authenticate(principal)) {
                pending.remove(proxy.sessionId());
                if (principal != OWNER_PRINCIPAL) {
                    readers.incrementAndGet();
                }
            }
        }

        public void onChallengedSession(final SessionProxy proxy, final long nowMs) {
            if (!proofs.containsKey(proxy.sessionId())) {
                finish(proxy);
            }
        }
    };

    static final AuthorisationService ROWS = (protocolId, actionId, type, principal) -> {
        final boolean ok = protocolId == MessageHeaderDecoder.SCHEMA_ID && (Arrays.equals(principal, OWNER_PRINCIPAL)
                || Arrays.stream(READ_ACTIONS).anyMatch(a -> a == actionId));
        if (!ok) {
            denied.incrementAndGet();
            if (actionId == StopReplayRequestDecoder.TEMPLATE_ID) {
                stopReplayDenied.incrementAndGet();
            }
        }
        return ok;
    };
}
