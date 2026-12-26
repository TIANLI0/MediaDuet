#include "FakePeer.h"

#include "TestStrings.h"

#include <doctest/doctest.h>

using namespace md;
using namespace md::test;
using link::TransportKind;

namespace {

struct Recorder : link::ConnectionManager::Listener {
    int ups = 0, downs = 0, revoked = 0;
    bool lastResumed = false;
    std::vector<proto::Envelope> envs;
    void onLinkUp(const std::string&, bool resumed) override {
        ++ups;
        lastResumed = resumed;
    }
    void onLinkDown(const std::string&) override { ++downs; }
    void onEnvelope(const std::string&, const proto::Envelope& e, uint64_t) override { envs.push_back(e); }
    void onBlob(const std::string&, const proto::BlobChunk&) override {}
    void onPeerRevoked(const std::string&) override { ++revoked; }
    void onStatusChanged() override {}
};

struct World {
    ManualScheduler s;
    FakeServer srv{s};
    FakeFactory fac{s, srv};
    Recorder rec;
    std::unique_ptr<link::ConnectionManager> cm;
    Bytes key = crypto::randomBytes(32);

    link::PeerRecord peer;

    explicit World(link::ConnMode mode = link::ConnMode::Auto, bool withLan = true, bool autoStart = true) {
        proto::DeviceInfo self;
        self.id = "0123456789abcdef0123456789abcdef";
        self.name = "PC";
        self.platform = "windows";
        srv.keys[self.id] = key;
        link::ConnectionManager::Config cfg;
        cfg.mode = mode;
        cm = std::make_unique<link::ConnectionManager>(s, fac, rec, self, std::vector<std::string>{"media.control"},
                                                       cfg);
        cm->setJitterSeed(42);
        link::PeerRecord p;
        p.id = srv.info.id;
        p.name = "Phone";
        p.platform = "android";
        p.btAddress = 0x112233445566;
        if (withLan) p.manualEndpoints.push_back({"192.0.2.10", 47321, "manual"});
        p.key = key;
        peer = p;
        if (autoStart) start();
    }
    void start() { cm->setPeers({peer}); }
    void bluetoothRisingEdge() {
        cm->onPeerBluetoothPresence(peer.id, false);
        cm->onPeerBluetoothPresence(peer.id, true);
    }
    std::optional<TransportKind> primary() { return cm->status().primary; }
};

} // namespace

TEST_CASE("Auto prefers LAN when both transports are available; Bluetooth stays a hot standby") {
    World w;
    w.s.advance(1000);
    CHECK(w.rec.ups == 1);
    CHECK(w.primary() == TransportKind::Lan);
    CHECK(w.cm->status().secondary == TransportKind::Bluetooth);
    // The server sends unsolicited messages on the primary the client designated.
    REQUIRE(w.srv.primaryConn());
    CHECK(w.srv.primaryConn()->t->kind() == TransportKind::Lan);
}

TEST_CASE("Auto without LAN uses Bluetooth and moves to LAN as soon as it appears") {
    World w(link::ConnMode::Auto, false, false);
    w.start();
    w.s.advance(1000);
    REQUIRE(w.primary() == TransportKind::Bluetooth);
    // The phone joins the PC's Wi-Fi: no LAN drop happened yet, so no stability wait.
    w.cm->onLanEndpoint(w.srv.info.id, {"192.0.2.10", 47321, "mdns"}, true);
    w.s.advance(1000);
    CHECK(w.primary() == TransportKind::Lan);
    CHECK(w.rec.ups == 1);
}

TEST_CASE("failover to Bluetooth, then stable switch-back to LAN") {
    World w;
    w.cm->setSwitchBackDelay(10'000);
    w.s.advance(1000);
    REQUIRE(w.primary() == TransportKind::Lan);

    w.fac.lanReachable = false;
    w.srv.kill(TransportKind::Lan);
    w.s.advance(100);
    CHECK(w.primary() == TransportKind::Bluetooth);
    CHECK(w.rec.downs == 0); // Bluetooth kept the session alive: no visible outage
    CHECK(w.srv.primaryConn()->t->kind() == TransportKind::Bluetooth);

    // The network comes back; LAN must be stable for the switch-back delay first.
    w.fac.lanReachable = true;
    w.cm->onNetworkChanged();
    w.s.advance(1000);
    CHECK(w.srv.liveConns(TransportKind::Lan) == 1);
    CHECK(w.primary() == TransportKind::Bluetooth);
    w.s.advance(9'500);
    CHECK(w.primary() == TransportKind::Lan);
    CHECK(w.rec.ups == 1);
}

TEST_CASE("a flapping LAN link needs longer to be trusted again") {
    World w;
    w.cm->setSwitchBackDelay(10'000);
    w.s.advance(1000);
    for (int i = 0; i < 2; ++i) {
        w.srv.kill(TransportKind::Lan);
        w.s.advance(100);
        CHECK(w.primary() == TransportKind::Bluetooth);
        w.cm->onNetworkChanged();
        w.s.advance(1000); // LAN reconnected
    }
    // Two drops -> 20 s stability required.
    w.s.advance(12'000);
    CHECK(w.primary() == TransportKind::Bluetooth);
    w.s.advance(10'000);
    CHECK(w.primary() == TransportKind::Lan);
}

TEST_CASE("commands in flight are re-sent after failover and executed exactly once") {
    World w;
    w.s.advance(1000);
    REQUIRE(w.primary() == TransportKind::Lan);
    int results = 0;
    bool ok = false;
    media::MediaCommand cmd;
    cmd.action = media::CommandAction::Pause;
    // Kill LAN right after sending, before the server processes it: the bytes are lost.
    uint64_t id = w.cm->sendCommand(cmd, [&](const link::CommandOutcome& o) {
        ++results;
        ok = o.ok;
    });
    REQUIRE(id != 0);
    w.fac.lanReachable = false;
    w.srv.kill(TransportKind::Lan);
    w.s.advance(500);
    CHECK(w.primary() == TransportKind::Bluetooth);
    CHECK(results == 1);
    CHECK(ok);
    CHECK(w.srv.executions[id] == 1);
}

TEST_CASE("the same peer message arriving on two transports is delivered once") {
    World w;
    w.s.advance(1000);
    REQUIRE(w.srv.liveConns(TransportKind::Bluetooth) == 1);
    REQUIRE(w.srv.liveConns(TransportKind::Lan) == 1);
    // Server re-sends one message (same id) on both links, as after an ambiguous failure.
    std::string sid = w.srv.primaryConn()->sid;
    auto& ss = w.srv.sessions[sid];
    uint64_t id = ss.nextId++;
    for (auto& c : w.srv.conns) {
        if (c->st != FakeServer::Conn::St::Up) continue;
        proto::Envelope e;
        e.type = "media.command";
        e.id = id;
        e.src = w.srv.info.id;
        e.sid = sid;
        e.body = {{"action", "pause"}, {"origin", "user"}};
        auto str = e.serialize();
        c->t->deliverToClient(c->chan->sealFrame(proto::Channel::Control, view(str)));
    }
    w.s.advance(50);
    int cmds = 0;
    for (auto& e : w.rec.envs)
        if (e.type == "media.command") ++cmds;
    CHECK(cmds == 1);
}

TEST_CASE("session is resumed after reconnect; a server restart creates a new session") {
    World w(link::ConnMode::BluetoothOnly);
    w.s.advance(1000);
    CHECK(w.rec.ups == 1);
    w.srv.kill(TransportKind::Bluetooth);
    w.s.advance(100);
    CHECK(w.rec.downs == 1);
    w.s.advance(5'000);
    CHECK(w.rec.ups == 2);
    CHECK(w.rec.lastResumed);

    w.srv.forgetSessions = true;
    w.srv.kill(TransportKind::Bluetooth);
    w.s.advance(5'000);
    CHECK(w.rec.ups == 3);
    CHECK_FALSE(w.rec.lastResumed);
}

TEST_CASE("LAN-only mode never touches Bluetooth; Bluetooth-only never touches LAN") {
    World lan(link::ConnMode::LanOnly);
    lan.s.advance(1000);
    CHECK(lan.fac.btAttempts == 0);
    CHECK(lan.primary() == TransportKind::Lan);

    World bt(link::ConnMode::BluetoothOnly);
    bt.s.advance(1000);
    CHECK(bt.fac.lanAttempts == 0);
    CHECK(bt.primary() == TransportKind::Bluetooth);
}

TEST_CASE("Bluetooth presence can expedite an idle retry when the phone returns") {
    World w(link::ConnMode::BluetoothOnly, true, false);
    w.fac.btReachable = false;
    w.start();
    w.s.advance(120'000);
    // 2,4,8,16,32,60,60 s ... -> far fewer attempts than one per second.
    CHECK(w.fac.btAttempts >= 5);
    CHECK(w.fac.btAttempts <= 10);
    int before = w.fac.btAttempts;
    w.fac.btReachable = true;
    w.cm->onPeerBluetoothPresence(w.srv.info.id, true);
    w.s.advance(500);
    CHECK(w.fac.btAttempts == before + 1);
    CHECK(w.primary() == TransportKind::Bluetooth);
}

TEST_CASE("Bluetooth presence caused by our own dial cannot defeat back-off while the phone sleeps") {
    World w(link::ConnMode::Auto, true, false);
    w.fac.btDelayMs = 3'000;
    w.start();
    w.s.advance(60'000);
    REQUIRE(w.primary() == TransportKind::Lan);
    REQUIRE(w.cm->status().secondary == TransportKind::Bluetooth);

    // Lose Wi-Fi and the standby. The radio still accepts RFCOMM, the app is asleep.
    w.fac.lanReachable = false;
    w.fac.btSilent = true;
    w.srv.kill(TransportKind::Lan);
    w.srv.kill(TransportKind::Bluetooth);
    int before = w.fac.btAttempts;
    int seen = before;
    for (int second = 0; second < 129 * 60; ++second) {
        w.s.advance(1'000);
        if (w.fac.btAttempts != seen) {
            seen = w.fac.btAttempts;
            w.bluetoothRisingEdge(); // Windows reports Connected before the application handshake.
        }
    }
    CHECK_FALSE(w.cm->isUp());
    CHECK(w.fac.btAttempts - before >= 10); // keep probing, even without any wake signal
    CHECK(w.fac.btAttempts - before <= 25);

    // The app wakes up and advertises LAN again during a long Bluetooth retry.
    w.fac.lanReachable = true;
    w.fac.btSilent = false;
    w.cm->onLanEndpoint(w.peer.id, {"192.0.2.10", 47321, "mdns"}, true);
    w.s.advance(500);
    CHECK(w.primary() == TransportKind::Lan);
    w.s.advance(4'000);
    CHECK(w.cm->status().secondary == TransportKind::Bluetooth);
}

TEST_CASE("Bluetooth presence during handshakes or just after failure cannot create a retry loop") {
    World w(link::ConnMode::Auto, false, false);
    w.fac.btSilent = true;
    w.start();
    // Repeated disconnect / connect notifications, including ones delayed past socket close.
    for (int i = 0; i < 30 * 60; ++i) {
        w.s.advance(1'000);
        w.bluetoothRisingEdge();
    }
    CHECK(w.fac.btAttempts <= 18);
    CHECK_FALSE(w.cm->isUp());

    // If even the socket stops opening, keep the existing slow back-off.
    w.fac.btReachable = false;
    int before = w.fac.btAttempts;
    w.s.advance(60 * 60'000);
    CHECK(w.fac.btAttempts - before <= 8);
    CHECK(w.fac.btAttempts > before);
}

TEST_CASE("Bluetooth can reconnect immediately during a long sleep back-off") {
    World w(link::ConnMode::Auto, false, false);
    w.fac.btSilent = true;
    w.start();
    w.s.advance(10 * 60'000);
    if (w.cm->status().state == link::LinkStatus::State::Connecting) w.s.advance(11'000);
    REQUIRE(w.cm->status().state == link::LinkStatus::State::Disconnected);
    int before = w.fac.btAttempts;
    w.fac.btSilent = false;
    SUBCASE("explicit connect") { w.cm->connectNow(w.peer.id); }
    SUBCASE("radio restored") {
        w.cm->onBluetoothRadio(false);
        w.cm->onBluetoothRadio(true);
    }
    SUBCASE("switch to Bluetooth only") { w.cm->setMode(link::ConnMode::BluetoothOnly); }
    SUBCASE("phone comes back while idle") { w.bluetoothRisingEdge(); }
    w.s.advance(500);
    CHECK(w.fac.btAttempts == before + 1);
    REQUIRE(w.primary() == TransportKind::Bluetooth);

    // A stable session clears the old failures even if presence expedited it.
    w.s.advance(31'000);
    w.srv.kill(TransportKind::Bluetooth);
    w.s.advance(3'000);
    CHECK(w.primary() == TransportKind::Bluetooth);
    CHECK(w.fac.btAttempts == before + 2);
}

TEST_CASE("Bluetooth-only mode keeps short probes when the app stops answering") {
    World w(link::ConnMode::BluetoothOnly, false, false);
    w.fac.btSilent = true;
    w.start();
    w.s.advance(30 * 60'000);
    CHECK(w.fac.btAttempts >= 22);
    CHECK(w.fac.btAttempts <= 36);
    w.fac.btSilent = false;
    w.s.advance(85'000); // One outstanding handshake, a 60 s wait + 20% jitter, then a dial.
    CHECK(w.primary() == TransportKind::Bluetooth);
}

TEST_CASE("no Bluetooth adapter: LAN keeps working") {
    World w;
    w.cm->onBluetoothRadio(false);
    w.s.advance(1000);
    CHECK(w.fac.btAttempts <= 1);
    CHECK(w.primary() == TransportKind::Lan);
}

TEST_CASE("revoked pairing stops reconnecting") {
    World w(link::ConnMode::BluetoothOnly, true, false);
    w.srv.keys.clear();
    w.start();
    w.s.advance(1000);
    CHECK(w.rec.revoked == 1);
    int attempts = w.fac.btAttempts;
    w.bluetoothRisingEdge();
    w.s.advance(300'000);
    CHECK(w.fac.btAttempts == attempts);
    CHECK(w.rec.ups == 0);
}

TEST_CASE("user disconnect stays disconnected until reconnect is requested") {
    World w;
    w.s.advance(1000);
    REQUIRE(w.cm->isUp());
    w.cm->disconnect(w.srv.info.id);
    w.bluetoothRisingEdge();
    w.s.advance(60'000);
    CHECK_FALSE(w.cm->isUp());
    w.cm->connectNow(w.srv.info.id);
    w.s.advance(1000);
    CHECK(w.cm->isUp());
}

TEST_CASE("heartbeat detects a silent dead link") {
    World w(link::ConnMode::LanOnly);
    w.s.advance(1000);
    REQUIRE(w.cm->isUp());
    // Make the server stop answering without closing the stream.
    for (auto& c : w.srv.conns) c->t->setServer(nullptr);
    w.s.advance(60'000 * 4 + 10'000);
    CHECK(w.rec.downs >= 1);
}

TEST_CASE("unsolicited peer messages are delivered once") {
    World w;
    w.s.advance(1000);
    REQUIRE(w.srv.push("media.snapshot", {{"gen", 1}, {"sessions", proto::json::array()}}));
    w.s.advance(10);
    int snaps = 0;
    for (auto& e : w.rec.envs)
        if (e.type == "media.snapshot") ++snaps;
    CHECK(snaps == 1);
}

namespace {
// The phone of the bug report: DNS-SD announces its Wi-Fi address; transport.info
// also reports an address that accepts TCP but never speaks our protocol.
constexpr const char* kGood = "192.168.1.20";
constexpr const char* kBad = "10.64.0.9";

void announce(World& w, const char* host) { w.cm->onLanEndpoint(w.srv.info.id, {host, 47321, "mdns"}, true); }
void reportBad(World& w) {
    REQUIRE(w.srv.push("transport.info", {{"lan", proto::json::array({{{"host", kGood}, {"port", 47321}},
                                                                      {{"host", kBad}, {"port", 47321}}})}}));
    w.s.advance(100);
}
} // namespace

TEST_CASE("LAN: an address that accepts but never handshakes does not block the good one") {
    World w(link::ConnMode::LanOnly, false, false);
    w.fac.lanHostMode[kBad] = "silent";
    // Worst case ordering: the silent address is a manual endpoint, ranked before DNS-SD...
    w.peer.manualEndpoints.push_back({kBad, 47321, "manual"});
    w.start();
    w.s.advance(100);
    CHECK(w.fac.attemptsTo(kBad) == 1);
    announce(w, kGood); // ...and the good one only appears later
    w.s.advance(1500);
    CHECK(w.cm->isUp());
    CHECK(w.fac.attemptsTo(kGood) >= 1);
}

TEST_CASE("LAN: silent address raced against a good one (happy eyeballs)") {
    World w(link::ConnMode::LanOnly, false, false);
    w.fac.lanHostMode[kBad] = "silent";
    w.peer.manualEndpoints = {{kBad, 47321, "manual"}, {kGood, 47321, "manual"}};
    w.start();
    w.s.advance(1000); // bad gets a 300 ms head start, then good races it and wins
    CHECK(w.cm->isUp());
    CHECK(w.fac.attemptsTo(kBad) == 1);
    CHECK(w.fac.attemptsTo(kGood) == 1);
}

TEST_CASE("LAN: phone app crash and restart reconnects without restarting the host") {
    World w(link::ConnMode::LanOnly, false, false);
    w.fac.lanHostMode[kBad] = "silent";
    w.start();
    announce(w, kGood);
    w.s.advance(1000);
    REQUIRE(w.cm->isUp());
    reportBad(w);
    w.s.advance(60'000); // a stable link

    // The app crashes: connections are refused for 5 s while it restarts.
    w.fac.lanHostMode[kGood] = "refuse";
    w.srv.kill(TransportKind::Lan);
    w.s.advance(5'000);
    CHECK_FALSE(w.cm->isUp());
    w.fac.lanHostMode[kGood] = "ok";
    w.s.advance(6'000);
    CHECK(w.cm->isUp()); // within a few seconds of the app being back
    // The silent address was tried at most once and is demoted after its handshake times out.
    CHECK(w.fac.attemptsTo(kBad) <= 1);

    // Next drop: the silent address is not even tried while the good one works.
    int bad = w.fac.attemptsTo(kBad);
    w.srv.kill(TransportKind::Lan);
    w.s.advance(3'000);
    CHECK(w.cm->isUp());
    CHECK(w.fac.attemptsTo(kBad) == bad);
}

TEST_CASE("LAN: re-announcement over DNS-SD resets the back-off") {
    World w(link::ConnMode::LanOnly, false, false);
    w.start();
    w.fac.lanHostMode[kGood] = "refuse";
    announce(w, kGood);
    w.s.advance(70'000); // back-off has grown to its 30 s cap
    int before = w.fac.lanAttempts;
    w.fac.lanHostMode[kGood] = "ok";
    announce(w, kGood); // the restarted app advertises again
    w.s.advance(500);
    CHECK(w.fac.lanAttempts == before + 1);
    CHECK(w.cm->isUp());
}

TEST_CASE("LAN: unconfirmed peer-reported addresses expire") {
    World w(link::ConnMode::LanOnly, false, false);
    w.fac.lanHostMode[kBad] = "refuse";
    w.start();
    announce(w, kGood);
    w.s.advance(1000);
    REQUIRE(w.cm->isUp());
    reportBad(w);
    w.cm->onLanEndpoint(w.srv.info.id, {kGood, 47321, "mdns"}, false); // DNS-SD lost it
    w.fac.lanHostMode[kGood] = "refuse";
    w.srv.kill(TransportKind::Lan);
    w.s.advance(5 * 60'000);
    CHECK(w.fac.attemptsTo(kBad) >= 1); // still a candidate while fresh
    int bad = w.fac.attemptsTo(kBad);
    w.s.advance(10 * 60'000);
    int badLater = w.fac.attemptsTo(kBad);
    w.s.advance(5 * 60'000);
    CHECK(w.fac.attemptsTo(kBad) == badLater); // expired: no longer tried
    CHECK(badLater >= bad);
    CHECK(w.fac.attemptsTo(kGood) > 1);         // the address that worked is kept
}

TEST_CASE("LAN: an address that never answers the TCP connect does not delay the next one") {
    World w(link::ConnMode::LanOnly, false, false);
    w.fac.lanHostMode[kBad] = "blackhole"; // fails only after the 3 s connect timeout
    w.peer.manualEndpoints = {{kBad, 47321, "manual"}, {kGood, 47321, "manual"}};
    w.start();
    w.s.advance(600); // the good address is dialled 300 ms later and wins
    CHECK(w.cm->isUp());
    CHECK(w.fac.attemptsTo(kBad) == 1);
    CHECK(w.fac.attemptsTo(kGood) == 1);
    REQUIRE(w.cm->upLanEndpoint(w.srv.info.id));
    CHECK(w.cm->upLanEndpoint(w.srv.info.id)->host == kGood);
    w.s.advance(5'000); // the late timeout of the stale address changes nothing
    CHECK(w.cm->isUp());
    CHECK(w.srv.liveConns(TransportKind::Lan) == 1);
}

TEST_CASE("LAN: a newly found address is dialled at once while a stale one is still connecting") {
    World w(link::ConnMode::LanOnly, false, false);
    w.fac.lanHostMode[kBad] = "blackhole";
    w.peer.manualEndpoints = {{kBad, 47321, "manual"}};
    w.start();
    w.s.advance(100);
    REQUIRE(w.fac.attemptsTo(kBad) == 1);
    announce(w, kGood); // DNS-SD (or a subnet scan) finds the phone's new address
    w.s.advance(200);
    CHECK(w.cm->isUp());
    CHECK(w.fac.attemptsTo(kGood) == 1);
}

TEST_CASE("LAN: endpoints remembered from an earlier run are dialled first at start-up") {
    World w(link::ConnMode::LanOnly, false, false);
    w.fac.lanHostMode[kBad] = "blackhole"; // the pairing address went stale
    w.peer.manualEndpoints = {{kBad, 47321, "manual"}};
    w.peer.recentEndpoints = {{kGood, 47321, "recent"}};
    w.start();
    w.s.advance(200);
    CHECK(w.cm->isUp());
    REQUIRE_FALSE(w.fac.lanHosts.empty());
    CHECK(w.fac.lanHosts.front() == kGood);
    CHECK(w.fac.attemptsTo(kBad) == 0); // never needed
}

TEST_CASE("LAN: every address of a cycle is dialled even when all of them are dark") {
    World w(link::ConnMode::LanOnly, false, false);
    w.fac.lanHostMode[kBad] = "blackhole";
    w.fac.lanHostMode[kGood] = "blackhole";
    w.peer.manualEndpoints = {{kBad, 47321, "manual"}, {kGood, 47321, "manual"}};
    w.start();
    w.s.advance(400);
    CHECK(w.fac.attemptsTo(kBad) == 1);
    CHECK(w.fac.attemptsTo(kGood) == 1);
    CHECK(w.cm->status().state == link::LinkStatus::State::Connecting);
    // Both time out; the next cycle comes after the back-off, not in a tight loop.
    w.s.advance(3'500);
    CHECK_FALSE(w.cm->isUp());
    CHECK(w.fac.lanAttempts <= 4);
    w.fac.lanHostMode[kGood] = "ok";
    w.s.advance(30'000);
    CHECK(w.cm->isUp());
}

TEST_CASE("the peer's app version is reported; no peers means no link (standalone)") {
    World w(link::ConnMode::Auto, true, false);
    w.srv.info.app = "1.1.0-beta";
    w.start();
    w.s.advance(1000);
    REQUIRE(w.rec.ups == 1);
    CHECK(w.cm->status().peerApp == "1.1.0-beta");
    // "This PC only": the host clears the peer list; the link goes down and nothing reconnects.
    w.cm->setPeers({});
    w.s.advance(120000);
    CHECK(w.cm->status().state == link::LinkStatus::State::NoPeer);
    CHECK_FALSE(w.cm->isUp());
    CHECK(w.rec.ups == 1);
}

TEST_CASE("LAN: the phone changes its IP; the new address over Bluetooth is used at once") {
    // The user's network: no DNS-SD, the phone moves between 10.x addresses.
    World w;
    w.s.advance(1000);
    REQUIRE(w.primary() == TransportKind::Lan);
    REQUIRE(w.srv.liveConns(TransportKind::Bluetooth) == 1);
    // The old address goes dark without a reset (the phone left it).
    w.fac.lanHostMode["192.0.2.10"] = "silent";
    for (auto& c : w.srv.conns)
        if (c->t->kind() == TransportKind::Lan) c->t->setServer(nullptr);
    // The phone reports its new address over its Bluetooth standby link.
    FakeServer::Conn* bt = nullptr;
    for (auto& c : w.srv.conns)
        if (c->t->kind() == TransportKind::Bluetooth && c->st == FakeServer::Conn::St::Up) bt = c.get();
    REQUIRE(bt);
    w.srv.sendSecure(*bt, "transport.info", {{"lan", proto::json::array({{{"host", "192.0.2.20"}, {"port", 47321}}})}});
    w.s.advance(6'000); // probe (5 s) fails, the new address connects right away
    CHECK(w.fac.attemptsTo("192.0.2.20") >= 1);
    CHECK(w.srv.liveConns(TransportKind::Lan) == 1);
    CHECK(w.rec.downs == 0); // Bluetooth carried the session meanwhile
    CHECK(w.cm->isUp());
    // The new address is preferred from now on; the old one is no longer tried first.
    w.s.advance(30'000);
    CHECK(w.primary() == TransportKind::Lan);
}

TEST_CASE("LAN: an unanswered heartbeat is followed up instead of waiting three intervals") {
    World w(link::ConnMode::LanOnly);
    w.s.advance(1000);
    REQUIRE(w.cm->isUp());
    for (auto& c : w.srv.conns) c->t->setServer(nullptr);
    // Idle heartbeat every 60 s, then 5 s for the pong and 5 s for the probe.
    w.s.advance(60'000 + 11'000);
    CHECK(w.rec.downs >= 1);
}

namespace {
int sentOver(World& w, TransportKind k, size_t from) {
    int n = 0;
    for (size_t i = from; i < w.srv.received.size(); ++i)
        if (w.srv.received[i].first == k) ++n;
    return n;
}
} // namespace

TEST_CASE("the Bluetooth standby carries nothing; it is probed when it takes over") {
    World w;
    w.s.advance(1000);
    REQUIRE(w.primary() == TransportKind::Lan);
    REQUIRE(w.cm->status().secondary == TransportKind::Bluetooth);
    w.cm->setMediaActive(true);
    w.cm->setMediaActive(false);
    w.cm->setMediaActive(true);
    size_t mark = w.srv.received.size();
    w.s.advance(30 * 60'000);
    CHECK(sentOver(w, TransportKind::Bluetooth, mark) == 0);
    CHECK(w.srv.liveConns(TransportKind::Bluetooth) == 1); // no heartbeat timeout either

    w.fac.lanReachable = false;
    w.srv.kill(TransportKind::Lan);
    mark = w.srv.received.size();
    w.s.advance(100);
    CHECK(w.primary() == TransportKind::Bluetooth);
    CHECK(sentOver(w, TransportKind::Bluetooth, mark) >= 2); // link.primary + probe
    w.s.advance(30 * 60'000);
    CHECK(w.primary() == TransportKind::Bluetooth);
    CHECK(w.rec.downs == 0);
}

TEST_CASE("a silent Bluetooth standby that stopped answering is dropped once it takes over") {
    World w;
    w.s.advance(1000);
    for (auto& c : w.srv.conns)
        if (c->t->kind() == TransportKind::Bluetooth) c->t->setServer(nullptr);
    w.s.advance(30 * 60'000);
    REQUIRE(w.cm->status().secondary == TransportKind::Bluetooth); // nothing noticed while idle
    w.fac.lanReachable = false;
    w.fac.btReachable = false;
    w.srv.kill(TransportKind::Lan);
    w.s.advance(100);
    CHECK(w.primary() == TransportKind::Bluetooth);
    w.s.advance(11'000); // 5 s for the probe, 5 s for the follow-up
    CHECK(w.rec.downs == 1);
    CHECK_FALSE(w.cm->isUp());
}

TEST_CASE("Repeated failed Bluetooth dials pause on a healthy LAN until fallback is needed") {
    World w(link::ConnMode::Auto, true, false);
    w.fac.btReachable = false;
    w.start();
    w.s.advance(30 * 60'000);
    REQUIRE(w.primary() == TransportKind::Lan);
    CHECK(w.fac.btAttempts == 3);
    int before = w.fac.btAttempts;
    w.fac.btReachable = true;
    w.fac.lanReachable = false;
    w.srv.kill(TransportKind::Lan);
    w.s.advance(500);
    CHECK(w.fac.btAttempts == before + 1);
    CHECK(w.primary() == TransportKind::Bluetooth);
}

TEST_CASE("A returning LAN stops repeated Bluetooth prompts even with ACL notifications") {
    World w(link::ConnMode::Auto, true, false);
    w.fac.lanReachable = false;
    w.fac.btReachable = false;
    w.fac.btDelayMs = 15'000; // Windows cancels a secure dial while the pairing dialog is still open.
    w.start();
    w.s.advance(5'000);
    w.fac.lanReachable = true;
    w.cm->onNetworkChanged();
    w.s.advance(1'000);
    REQUIRE(w.primary() == TransportKind::Lan);
    for (int i = 0; i < 80; ++i) {
        w.s.advance(30'000);
        w.bluetoothRisingEdge();
    }
    REQUIRE(w.fac.btAttempts == 3);
    REQUIRE(w.primary() == TransportKind::Lan);
    w.fac.btReachable = true;
    w.fac.btDelayMs = 300;
    SUBCASE("manual reconnect") { w.cm->connectNow(w.peer.id); }
    SUBCASE("radio restored") {
        w.cm->onBluetoothRadio(false);
        w.cm->onBluetoothRadio(true);
    }
    SUBCASE("Bluetooth only") { w.cm->setMode(link::ConnMode::BluetoothOnly); }
    w.s.advance(1'000);
    CHECK(w.fac.btAttempts == 4);
    CHECK((w.cm->status().secondary == TransportKind::Bluetooth || w.primary() == TransportKind::Bluetooth));
}

TEST_CASE("clock sync: pongs with the phone's clock map its snapshot times to ours") {
    World w(link::ConnMode::LanOnly);
    w.s.advance(5000); // link up + the sync burst after the primary was chosen
    REQUIRE(w.cm->isUp());
    CHECK(w.cm->status().clockErrorMs >= 0);
    int64_t now = w.s.nowMs();
    // A snapshot whose positions hold 250 ms ago on the phone's clock.
    CHECK(w.cm->remoteAnchor(now - 250 + w.srv.clockOffsetMs) == now - 250);
    // Never in the future; without `at` it is now − RTT/2 (0 in the fake).
    CHECK(w.cm->remoteAnchor(now + 500 + w.srv.clockOffsetMs) == now);
    CHECK(w.cm->remoteAnchor(std::nullopt) == now);
}

TEST_CASE("clock sync: an older phone without rt keeps the RTT fallback") {
    World w(link::ConnMode::LanOnly, true, false);
    w.srv.pongWithRt = false;
    w.start();
    w.s.advance(5000);
    REQUIRE(w.cm->isUp());
    CHECK(w.cm->status().clockErrorMs == -1);
    int64_t now = w.s.nowMs();
    CHECK(w.cm->remoteAnchor(now - 250 + w.srv.clockOffsetMs) == now);
}
