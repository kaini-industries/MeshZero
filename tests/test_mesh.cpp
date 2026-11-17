// SPDX-License-Identifier: GPL-3.0-only
// Unit tests for the client-side model of the mesh (src/ui/mesh.cpp). A small
// in-process service stands in for meshzerod, so the model is driven through
// its real transport as well as through handle_frame().
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include "common/proto.h"
#include "common/util.h"
#include "ui/mesh.h"

using namespace mz;

static int failures = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

namespace {

constexpr uint32_t kMe   = 0x4d5a0001;
constexpr uint32_t kAnna = 0xa1b2c301;
constexpr uint32_t kBram = 0xa1b2c302;

// ------------------------------------------------------------ frame builders

meshtastic_FromRadio my_info_frame(uint32_t num)
{
    meshtastic_FromRadio msg  = meshtastic_FromRadio_init_zero;
    msg.which_payload_variant = meshtastic_FromRadio_my_info_tag;
    msg.my_info.my_node_num   = num;
    return msg;
}

meshtastic_User make_user(const char* short_name, const char* long_name, int key_byte = -1)
{
    meshtastic_User user = meshtastic_User_init_zero;
    snprintf(user.short_name, sizeof(user.short_name), "%s", short_name);
    snprintf(user.long_name, sizeof(user.long_name), "%s", long_name);
    if (key_byte >= 0) {
        user.public_key.size = 32;
        memset(user.public_key.bytes, key_byte, 32);
    }
    return user;
}

meshtastic_FromRadio node_frame(uint32_t num, const char* short_name, const char* long_name, int key_byte = -1)
{
    meshtastic_FromRadio msg  = meshtastic_FromRadio_init_zero;
    msg.which_payload_variant = meshtastic_FromRadio_node_info_tag;
    msg.node_info.num         = num;
    msg.node_info.has_user    = true;
    msg.node_info.user        = make_user(short_name, long_name, key_byte);
    return msg;
}

meshtastic_FromRadio channel_frame(int index, meshtastic_Channel_Role role, const char* name)
{
    meshtastic_FromRadio msg  = meshtastic_FromRadio_init_zero;
    msg.which_payload_variant = meshtastic_FromRadio_channel_tag;
    msg.channel.index         = static_cast<int8_t>(index);
    msg.channel.role          = role;
    msg.channel.has_settings  = true;
    snprintf(msg.channel.settings.name, sizeof(msg.channel.settings.name), "%s", name);
    msg.channel.settings.psk.size     = 1;
    msg.channel.settings.psk.bytes[0] = 1;
    return msg;
}

meshtastic_FromRadio lora_frame(meshtastic_Config_LoRaConfig_RegionCode region)
{
    meshtastic_FromRadio msg              = meshtastic_FromRadio_init_zero;
    msg.which_payload_variant             = meshtastic_FromRadio_config_tag;
    msg.config.which_payload_variant      = meshtastic_Config_lora_tag;
    msg.config.payload_variant.lora.region     = region;
    msg.config.payload_variant.lora.use_preset = true;
    msg.config.payload_variant.lora.hop_limit  = 3;
    msg.config.payload_variant.lora.tx_enabled = true;
    return msg;
}

meshtastic_FromRadio config_frame(pb_size_t config_tag)
{
    meshtastic_FromRadio msg         = meshtastic_FromRadio_init_zero;
    msg.which_payload_variant        = meshtastic_FromRadio_config_tag;
    msg.config.which_payload_variant = config_tag;
    return msg;
}

meshtastic_FromRadio module_frame(pb_size_t module_tag)
{
    meshtastic_FromRadio msg               = meshtastic_FromRadio_init_zero;
    msg.which_payload_variant              = meshtastic_FromRadio_moduleConfig_tag;
    msg.moduleConfig.which_payload_variant = module_tag;
    return msg;
}

meshtastic_FromRadio packet_frame(uint32_t from, uint32_t to, meshtastic_PortNum port, const std::string& payload,
                                  uint32_t id = 0, uint32_t request_id = 0, uint8_t channel = 0)
{
    meshtastic_FromRadio msg  = meshtastic_FromRadio_init_zero;
    msg.which_payload_variant = meshtastic_FromRadio_packet_tag;
    meshtastic_MeshPacket& p  = msg.packet;
    p.from                    = from;
    p.to                      = to;
    p.id                      = id;
    p.channel                 = channel;
    p.rx_time                 = now_s();
    p.which_payload_variant   = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum         = port;
    p.decoded.request_id      = request_id;
    memcpy(p.decoded.payload.bytes, payload.data(), payload.size());
    p.decoded.payload.size = static_cast<pb_size_t>(payload.size());
    return msg;
}

meshtastic_FromRadio text_frame(uint32_t from, uint32_t to, const std::string& text, uint32_t id, uint8_t channel = 0)
{
    return packet_frame(from, to, meshtastic_PortNum_TEXT_MESSAGE_APP, text, id, 0, channel);
}

meshtastic_FromRadio nodeinfo_frame(uint32_t from, const meshtastic_User& user)
{
    return packet_frame(from, kBroadcast, meshtastic_PortNum_NODEINFO_APP, pb_encode_msg(meshtastic_User_fields, user), 7);
}

meshtastic_FromRadio routing_frame(uint32_t from, uint32_t request_id, meshtastic_Routing_Error error)
{
    meshtastic_Routing routing = meshtastic_Routing_init_zero;
    routing.which_variant      = meshtastic_Routing_error_reason_tag;
    routing.error_reason       = error;
    return packet_frame(from, kMe, meshtastic_PortNum_ROUTING_APP, pb_encode_msg(meshtastic_Routing_fields, routing), 0,
                        request_id);
}

std::string encode(const meshtastic_FromRadio& msg)
{
    return pb_encode_msg(meshtastic_FromRadio_fields, msg);
}

// The configuration a freshly connected model is given.
std::vector<meshtastic_FromRadio> default_config()
{
    return {
        my_info_frame(kMe),
        node_frame(kMe, "MZ01", "MeshZero Dev", 0x01),
        channel_frame(0, meshtastic_Channel_Role_PRIMARY, ""),
        channel_frame(1, meshtastic_Channel_Role_SECONDARY, "Friends"),
        lora_frame(meshtastic_Config_LoRaConfig_RegionCode_EU_868),
        node_frame(kAnna, "ANNA", "Anna Rooftop", 0xa1),
        node_frame(kBram, "BRAM", "Bram Mobile", 0xb2),
    };
}

// ------------------------------------------------------------------ service

// Stands in for meshzerod: accepts the model's connection, answers its
// configuration request and records everything it sends.
class Service {
public:
    Service()
    {
        listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        listen(listen_fd_, 1);
        socklen_t len = sizeof(addr);
        getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);
        fcntl(listen_fd_, F_SETFL, fcntl(listen_fd_, F_GETFL, 0) | O_NONBLOCK);
    }
    ~Service()
    {
        if (fd_ >= 0) close(fd_);
        close(listen_fd_);
    }
    uint16_t port() const { return port_; }

    void send(const meshtastic_FromRadio& msg)
    {
        const std::string frame = frame_wrap(encode(msg));
        if (fd_ >= 0 && write(fd_, frame.data(), frame.size()) != static_cast<ssize_t>(frame.size())) CHECK(false);
    }

    // Runs the model and the service until `done` holds.
    bool pump(Mesh& mesh, const std::function<bool()>& done, int timeout_ms = 3000)
    {
        const uint64_t until = now_ms() + static_cast<uint64_t>(timeout_ms);
        while (true) {
            mesh.poll();
            if (fd_ < 0) {
                fd_ = accept(listen_fd_, nullptr, nullptr);
                if (fd_ >= 0) fcntl(fd_, F_SETFL, fcntl(fd_, F_GETFL, 0) | O_NONBLOCK);
            }
            if (fd_ >= 0) {
                uint8_t buf[2048];
                ssize_t n;
                while ((n = read(fd_, buf, sizeof(buf))) > 0) {
                    parser_.feed(buf, static_cast<size_t>(n), [this](const std::string& payload) { on_frame(payload); });
                }
            }
            if (done()) return true;
            if (now_ms() >= until) return false;
            usleep(500);
        }
    }

    // Runs both for a fixed time, for things that must not happen.
    void settle(Mesh& mesh, int ms = 50)
    {
        pump(mesh, [] { return false; }, ms);
    }

    // Connects the model and takes it through the configuration handshake.
    bool sync(Mesh& mesh, std::vector<meshtastic_FromRadio> config = default_config())
    {
        config_ = std::move(config);
        mesh.configure("127.0.0.1", port_);
        return pump(mesh, [&mesh] { return mesh.ready(); });
    }

    // Makes the model ask for the configuration again and answers with `config`.
    bool resync(Mesh& mesh, std::vector<meshtastic_FromRadio> config)
    {
        config_            = std::move(config);
        const int answered = syncs_;
        mesh.resync();
        if (!pump(mesh, [this, answered] { return syncs_ > answered; })) return false;
        settle(mesh);  // let the model read the answer
        return true;
    }

    // Packets the model sent on the given port, oldest first.
    std::vector<meshtastic_MeshPacket> packets(meshtastic_PortNum port) const
    {
        std::vector<meshtastic_MeshPacket> out;
        for (const auto& msg : sent) {
            if (msg.which_payload_variant == meshtastic_ToRadio_packet_tag &&
                msg.packet.which_payload_variant == meshtastic_MeshPacket_decoded_tag && msg.packet.decoded.portnum == port) {
                out.push_back(msg.packet);
            }
        }
        return out;
    }

    std::vector<meshtastic_ToRadio> sent;

private:
    void on_frame(const std::string& payload)
    {
        meshtastic_ToRadio msg = meshtastic_ToRadio_init_zero;
        if (!pb_decode_msg(meshtastic_ToRadio_fields, payload, msg)) {
            CHECK(false);
            return;
        }
        sent.push_back(msg);
        if (msg.which_payload_variant != meshtastic_ToRadio_want_config_id_tag) return;
        for (const auto& frame : config_) send(frame);
        meshtastic_FromRadio done  = meshtastic_FromRadio_init_zero;
        done.which_payload_variant = meshtastic_FromRadio_config_complete_id_tag;
        done.config_complete_id    = msg.want_config_id;
        send(done);
        ++syncs_;
    }

    int listen_fd_ = -1;
    int fd_        = -1;
    uint16_t port_ = 0;
    int syncs_     = 0;
    FrameParser parser_;
    std::vector<meshtastic_FromRadio> config_;
};

// Every test gets empty state directories, so nothing is read from (or
// written to) the real ones.
std::string fresh_state()
{
    char tmpl[] = "/tmp/mzmeshXXXXXX";
    const char* dir = mkdtemp(tmpl);
    if (!dir) {
        CHECK(false);
        return "/tmp";
    }
    setenv("MESHZERO_STATE_DIR", dir, 1);
    setenv("XDG_STATE_HOME", dir, 1);
    return dir;
}

void remove_state(const std::string& dir)
{
    if (dir.rfind("/tmp/mzmesh", 0) != 0) return;
    const std::string cmd = "rm -rf '" + dir + "'";
    if (system(cmd.c_str()) != 0) CHECK(false);
}

int count_events(const Mesh& mesh, UiEvent::Type type)
{
    int n = 0;
    for (const auto& e : mesh.events) n += e.type == type ? 1 : 0;
    return n;
}

// ---------------------------------------------------------------------- tests

void test_sync()
{
    const std::string dir = fresh_state();
    {
        Service service;
        Mesh mesh;
        CHECK(!mesh.ready());
        CHECK(service.sync(mesh));
        CHECK(mesh.ready() && mesh.ever_ready());
        CHECK(mesh.my_num == kMe);
        CHECK(mesh.nodes.size() == 3);
        CHECK(mesh.short_name(kAnna) == "ANNA");
        CHECK(mesh.long_name(kBram) == "Bram Mobile");
        CHECK(mesh.short_name(0x12345678) == "5678");
        CHECK(mesh.channel_enabled(0) && mesh.channel_enabled(1) && !mesh.channel_enabled(2));
        CHECK(mesh.channel_name(1) == "Friends");
        CHECK(mesh.channel_name(0) == "LongFast");  // unnamed: known by the modem preset
        CHECK(!mesh.region_unset());
        // One conversation per enabled channel, before anything was said.
        CHECK(mesh.chats.count(ChatKey{false, 0}) == 1 && mesh.chats.count(ChatKey{false, 1}) == 1);
        CHECK(mesh.chats.count(ChatKey{false, 2}) == 0);
    }
    remove_state(dir);
}

void test_incoming_text()
{
    const std::string dir = fresh_state();
    {
        Service service;
        Mesh mesh;
        CHECK(service.sync(mesh));
        mesh.events.clear();

        const uint32_t rev = mesh.rev_chats;
        service.send(text_frame(kAnna, kBroadcast, "Good morning mesh!", 100, 1));
        CHECK(service.pump(mesh, [&mesh] { return !mesh.chat(ChatKey{false, 1}).msgs.empty(); }));
        const Chat& channel = mesh.chat(ChatKey{false, 1});
        CHECK(channel.msgs.size() == 1 && channel.msgs[0].text == "Good morning mesh!");
        CHECK(!channel.msgs[0].outgoing && channel.msgs[0].from == kAnna);
        CHECK(channel.unread == 1 && mesh.total_unread() == 1);
        CHECK(mesh.rev_chats != rev);
        CHECK(count_events(mesh, UiEvent::NewMessage) == 1);

        // The radio can deliver the same packet twice; it is shown once.
        mesh.handle_frame(encode(text_frame(kAnna, kBroadcast, "Good morning mesh!", 100, 1)));
        CHECK(mesh.chat(ChatKey{false, 1}).msgs.size() == 1);

        // A direct message opens a conversation with its sender.
        mesh.handle_frame(encode(text_frame(kBram, kMe, "Are you there?", 101)));
        const Chat& dm = mesh.chat(ChatKey{true, kBram});
        CHECK(dm.msgs.size() == 1 && dm.unread == 1);
        CHECK(mesh.total_unread() == 2);
        CHECK(mesh.chat_title(ChatKey{true, kBram}) == "Bram Mobile");

        // Opening a conversation marks it read; messages arriving while it is
        // open are not counted and raise no notice.
        const ChatKey key{true, kBram};
        mesh.set_active_chat(&key);
        CHECK(mesh.chat(key).unread == 0);
        mesh.events.clear();
        mesh.handle_frame(encode(text_frame(kBram, kMe, "Hello?", 102)));
        CHECK(mesh.chat(key).msgs.size() == 2 && mesh.chat(key).unread == 0);
        CHECK(count_events(mesh, UiEvent::NewMessage) == 0);
        mesh.set_active_chat(nullptr);
    }
    remove_state(dir);
}

void test_send_and_ack()
{
    const std::string dir = fresh_state();
    {
        Service service;
        Mesh mesh;
        CHECK(service.sync(mesh));
        const ChatKey dm{true, kAnna};

        CHECK(mesh.send_text(dm, "On my way"));
        CHECK(service.pump(mesh, [&service] { return service.packets(meshtastic_PortNum_TEXT_MESSAGE_APP).size() == 1; }));
        const meshtastic_MeshPacket sent = service.packets(meshtastic_PortNum_TEXT_MESSAGE_APP)[0];
        CHECK(sent.to == kAnna && sent.want_ack && sent.id != 0);
        CHECK(std::string(reinterpret_cast<const char*>(sent.decoded.payload.bytes), sent.decoded.payload.size) == "On my way");
        CHECK(mesh.chat(dm).msgs.size() == 1 && mesh.chat(dm).msgs[0].ack == AckState::Pending);

        // Relayed by a neighbour first, then acknowledged by the recipient.
        mesh.handle_frame(encode(routing_frame(kMe, sent.id, meshtastic_Routing_Error_NONE)));
        CHECK(mesh.chat(dm).msgs[0].ack == AckState::Implicit);
        mesh.handle_frame(encode(routing_frame(kAnna, sent.id, meshtastic_Routing_Error_NONE)));
        CHECK(mesh.chat(dm).msgs[0].ack == AckState::Acked);
        // A real acknowledgement is final.
        mesh.handle_frame(encode(routing_frame(kMe, sent.id, meshtastic_Routing_Error_MAX_RETRANSMIT)));
        CHECK(mesh.chat(dm).msgs[0].ack == AckState::Acked);

        CHECK(mesh.send_text(dm, "Still there?"));
        CHECK(service.pump(mesh, [&service] { return service.packets(meshtastic_PortNum_TEXT_MESSAGE_APP).size() == 2; }));
        const uint32_t second = service.packets(meshtastic_PortNum_TEXT_MESSAGE_APP)[1].id;
        CHECK(second != sent.id);
        mesh.handle_frame(encode(routing_frame(kMe, second, meshtastic_Routing_Error_NO_ROUTE)));
        CHECK(mesh.chat(dm).msgs[1].ack == AckState::Failed);
        CHECK(mesh.chat(dm).msgs[1].ack_error == meshtastic_Routing_Error_NO_ROUTE);

        // An empty message is not sent.
        CHECK(!mesh.send_text(dm, ""));
        CHECK(mesh.chat(dm).msgs.size() == 2);
    }
    remove_state(dir);
}

void test_frames_without_link()
{
    const std::string dir = fresh_state();
    {
        Mesh mesh;
        const uint32_t rev = mesh.rev_nodes;
        mesh.handle_frame(encode(my_info_frame(kMe)));
        mesh.handle_frame(encode(node_frame(kAnna, "ANNA", "Anna Rooftop")));
        CHECK(mesh.my_num == kMe && mesh.nodes.size() == 1 && mesh.rev_nodes != rev);
        CHECK(!mesh.ready());
        // Not connected: nothing can be sent.
        CHECK(!mesh.send_text(ChatKey{true, kAnna}, "hello"));
        // Garbage is ignored.
        mesh.handle_frame("\xff\xff\xff\xff");
        CHECK(mesh.nodes.size() == 1);

        // A different radio identity invalidates what was known.
        mesh.handle_frame(encode(my_info_frame(kMe + 1)));
        CHECK(mesh.my_num == kMe + 1 && mesh.nodes.empty());
    }
    remove_state(dir);
}

// Finding 12: a known node's public key is pinned, as in the firmware.
void test_key_pinning()
{
    const meshtastic_User anna      = make_user("ANNA", "Anna Rooftop", 0xa1);
    const meshtastic_User anna_new  = make_user("ANNA", "Anna Renamed", 0xa1);
    const meshtastic_User imposter  = make_user("ANNA", "Anna Rooftop", 0x66);
    const meshtastic_User keyless   = make_user("ANNA", "Anna Rooftop");
    const meshtastic_User self      = make_user("MZ01", "MeshZero Dev", 0x01);
    const meshtastic_User self_copy = make_user("EVIL", "Copycat", 0x01);

    CHECK(accept_user_update(nullptr, anna, &self));       // first sighting
    CHECK(accept_user_update(&keyless, anna, &self));      // a known node gains a key
    CHECK(accept_user_update(&anna, anna_new, &self));     // same key, new name
    CHECK(!accept_user_update(&anna, imposter, &self));    // different key
    CHECK(!accept_user_update(&anna, keyless, &self));     // key withdrawn
    CHECK(accept_user_update(&keyless, keyless, &self));   // no keys involved at all
    CHECK(!accept_user_update(nullptr, self_copy, &self)); // somebody advertising our key
    CHECK(accept_user_update(nullptr, anna, nullptr));

    const std::string dir = fresh_state();
    {
        Service service;
        Mesh mesh;
        CHECK(service.sync(mesh));

        // The same key may rename the node.
        mesh.handle_frame(encode(nodeinfo_frame(kAnna, anna_new)));
        CHECK(mesh.long_name(kAnna) == "Anna Renamed");

        // Another key, or none, changes nothing: neither the key nor the name.
        meshtastic_User fake = make_user("FAKE", "Not Anna", 0x66);
        mesh.handle_frame(encode(nodeinfo_frame(kAnna, fake)));
        CHECK(mesh.long_name(kAnna) == "Anna Renamed" && mesh.short_name(kAnna) == "ANNA");
        CHECK(mesh.node(kAnna)->user.public_key.bytes[0] == 0xa1);
        mesh.handle_frame(encode(nodeinfo_frame(kAnna, make_user("FAKE", "Not Anna"))));
        CHECK(mesh.long_name(kAnna) == "Anna Renamed");
        CHECK(mesh.node(kAnna)->user.public_key.size == 32);

        // The rejected packet still shows that something is transmitting.
        CHECK(mesh.node(kAnna)->last_heard != 0);

        // A new node is learned, key and all.
        constexpr uint32_t kCleo = 0xa1b2c304;
        mesh.handle_frame(encode(nodeinfo_frame(kCleo, make_user("CLEO", "Cleo", 0xc4))));
        CHECK(mesh.long_name(kCleo) == "Cleo" && mesh.node(kCleo)->user.public_key.size == 32);

        // NodeInfo that claims to come from this device is ignored.
        mesh.handle_frame(encode(nodeinfo_frame(kMe, make_user("EVIL", "Not me", 0x01))));
        CHECK(mesh.long_name(kMe) == "MeshZero Dev");
        // So is a stranger advertising this device's key.
        mesh.handle_frame(encode(nodeinfo_frame(0x0badcafe, self_copy)));
        CHECK(mesh.node(0x0badcafe) == nullptr || !mesh.node(0x0badcafe)->has_user);

        // What the radio itself reports is authoritative: it has applied the
        // same rule already, and a node can be removed and met again.
        mesh.handle_frame(encode(node_frame(kAnna, "ANNA", "Anna Rekeyed", 0x77)));
        CHECK(mesh.long_name(kAnna) == "Anna Rekeyed" && mesh.node(kAnna)->user.public_key.bytes[0] == 0x77);
    }
    remove_state(dir);
}

// Finding 17: settings pages only open on what the radio actually sent.
void test_config_presence()
{
    const std::string dir = fresh_state();
    {
        Service service;
        Mesh mesh;
        CHECK(!mesh.has_config(meshtastic_Config_lora_tag) && !mesh.has_channel(0) && !mesh.has_owner());

        std::vector<meshtastic_FromRadio> config = default_config();
        config.push_back(config_frame(meshtastic_Config_security_tag));
        config.push_back(module_frame(meshtastic_ModuleConfig_mqtt_tag));
        CHECK(service.sync(mesh, config));
        CHECK(mesh.has_owner());
        CHECK(mesh.has_config(meshtastic_Config_lora_tag) && mesh.has_config(meshtastic_Config_security_tag));
        CHECK(!mesh.has_config(meshtastic_Config_device_tag) && !mesh.has_config(meshtastic_Config_position_tag));
        CHECK(mesh.has_module_config(meshtastic_ModuleConfig_mqtt_tag));
        CHECK(!mesh.has_module_config(meshtastic_ModuleConfig_telemetry_tag));
        CHECK(!mesh.has_config(9999) && !mesh.has_module_config(9999));
        CHECK(mesh.has_channel(0) && mesh.has_channel(1) && !mesh.has_channel(2));
        CHECK(!mesh.has_channel(-1) && !mesh.has_channel(kMaxChannels));

        // A later sync that leaves a section out (a radio that was reset, or
        // replaced) must not leave the old values looking current.
        CHECK(service.resync(mesh, {my_info_frame(kMe), node_frame(kMe, "MZ01", "MeshZero Dev", 0x01),
                                    channel_frame(0, meshtastic_Channel_Role_PRIMARY, ""),
                                    config_frame(meshtastic_Config_device_tag)}));
        CHECK(mesh.ready());
        CHECK(mesh.has_config(meshtastic_Config_device_tag));
        CHECK(!mesh.has_config(meshtastic_Config_lora_tag) && !mesh.has_config(meshtastic_Config_security_tag));
        CHECK(!mesh.has_module_config(meshtastic_ModuleConfig_mqtt_tag));
        CHECK(mesh.has_channel(0) && !mesh.has_channel(1));

        // A section pushed between syncs counts as received.
        mesh.handle_frame(encode(lora_frame(meshtastic_Config_LoRaConfig_RegionCode_US)));
        CHECK(mesh.has_config(meshtastic_Config_lora_tag));
        mesh.handle_frame(encode(channel_frame(3, meshtastic_Channel_Role_SECONDARY, "Hiking")));
        CHECK(mesh.has_channel(3));
    }
    remove_state(dir);

    // Saving the security page without the private key would make the
    // firmware generate a new identity.
    meshtastic_Config_SecurityConfig security = meshtastic_Config_SecurityConfig_init_zero;
    security.public_key.size                  = 32;
    CHECK(!security_save_error(security, false).empty());
    CHECK(security_save_error(security, true).empty());  // licensed operators have no keys
    security.private_key.size = 32;
    CHECK(security_save_error(security, false).empty());
    security.private_key.size = 16;
    CHECK(!security_save_error(security, false).empty());
}

}  // namespace

int main()
{
    test_sync();
    test_incoming_text();
    test_send_and_ack();
    test_frames_without_link();
    test_key_pinning();
    test_config_presence();
    if (failures == 0) printf("all tests passed\n");
    return failures == 0 ? 0 : 1;
}
