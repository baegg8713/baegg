#include "hid_worker.hpp"

#include <gio/gio.h>
#include <algorithm>
#include <map>
#include <stdexcept>
#include <string_view>

namespace pi {
namespace {

constexpr char bluez[] = "org.bluez";
constexpr char root[] = "/com/example/pi5bleabs";
constexpr char props[] = "org.freedesktop.DBus.Properties";
constexpr char objects[] = "org.freedesktop.DBus.ObjectManager";
constexpr char service[] = "org.bluez.GattService1";
constexpr char characteristic[] = "org.bluez.GattCharacteristic1";
constexpr char descriptor[] = "org.bluez.GattDescriptor1";
constexpr char advertisement[] = "org.bluez.LEAdvertisement1";
constexpr char agent[] = "org.bluez.Agent1";
constexpr char adapter_iface[] = "org.bluez.Adapter1";
constexpr char gatt_manager[] = "org.bluez.GattManager1";
constexpr char adv_manager[] = "org.bluez.LEAdvertisingManager1";
constexpr char agent_manager[] = "org.bluez.AgentManager1";
constexpr char bluez_path[] = "/org/bluez";
const std::string adv_path = std::string(root) + "/advertisement0";
const std::string agent_path = std::string(root) + "/agent";

constexpr char introspection[] = R"xml(<node>
<interface name='org.freedesktop.DBus.ObjectManager'>
 <method name='GetManagedObjects'><arg type='a{oa{sa{sv}}}' direction='out'/></method>
</interface>
<interface name='org.bluez.GattService1'>
 <property name='UUID' type='s' access='read'/><property name='Primary' type='b' access='read'/>
</interface>
<interface name='org.bluez.GattCharacteristic1'>
 <property name='UUID' type='s' access='read'/><property name='Service' type='o' access='read'/>
 <property name='Flags' type='as' access='read'/><property name='Value' type='ay' access='read'/>
 <property name='Notifying' type='b' access='read'/><property name='Descriptors' type='ao' access='read'/>
 <method name='ReadValue'><arg type='a{sv}' direction='in'/><arg type='ay' direction='out'/></method>
 <method name='WriteValue'><arg type='ay' direction='in'/><arg type='a{sv}' direction='in'/></method>
 <method name='StartNotify'/><method name='StopNotify'/>
</interface>
<interface name='org.bluez.GattDescriptor1'>
 <property name='UUID' type='s' access='read'/><property name='Characteristic' type='o' access='read'/>
 <property name='Flags' type='as' access='read'/>
 <method name='ReadValue'><arg type='a{sv}' direction='in'/><arg type='ay' direction='out'/></method>
</interface>
<interface name='org.bluez.LEAdvertisement1'>
 <property name='Type' type='s' access='read'/><property name='ServiceUUIDs' type='as' access='read'/>
 <property name='LocalName' type='s' access='read'/><property name='Appearance' type='q' access='read'/>
 <property name='Discoverable' type='b' access='read'/><method name='Release'/>
</interface>
<interface name='org.bluez.Agent1'>
 <method name='Release'/><method name='Cancel'/>
 <method name='RequestAuthorization'><arg type='o' direction='in'/></method>
 <method name='DisplayPinCode'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>
 <method name='DisplayPasskey'><arg type='o' direction='in'/><arg type='u' direction='in'/><arg type='q' direction='in'/></method>
 <method name='RequestConfirmation'><arg type='o' direction='in'/><arg type='u' direction='in'/></method>
 <method name='AuthorizeService'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>
</interface>
</node>)xml";

using Variant = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;

std::string uuid(std::string_view short_id) {
    return "0000" + std::string(short_id) + "-0000-1000-8000-00805f9b34fb";
}

std::vector<uint8_t> report_map() {
    constexpr char hex[] =
        "05010906a1018501050719e029e71500250175019508810295017508810195057501"
        "050819012905910295017503910195067508150025650507190029658100c0"
        "05010902a10185020901a10005091901290315002501950375018102950175058101"
        "05010930093109381581257f750895038106c0c0"
        "05010902a10185030901a10005091901290315002501950375018102950175058103"
        "050109300931150026ff7f751095028102c0c0";
    std::vector<uint8_t> bytes;
    for (size_t i = 0; i + 1 < sizeof(hex) - 1; i += 2)
        bytes.push_back(static_cast<uint8_t>(std::stoi(std::string(hex + i, 2), nullptr, 16)));
    return bytes;
}

GVariant* byte_array(const uint8_t* data, size_t size) {
    return g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, data, size, 1);
}

GVariant* strings(const std::vector<std::string>& value, bool paths = false) {
    std::vector<const char*> raw;
    for (const auto& item : value) raw.push_back(item.c_str());
    return paths ? g_variant_new_objv(raw.data(), raw.size()) : g_variant_new_strv(raw.data(), raw.size());
}

std::runtime_error dbus_error(const std::string& operation, GError* error) {
    std::string detail = error ? error->message : "D-Bus error";
    g_clear_error(&error);
    return std::runtime_error(operation + ": " + detail);
}

struct Attribute {
    const char* iface;
    std::string uuid;
    std::string parent;
    std::vector<std::string> flags;
    std::vector<uint8_t> value;
    std::vector<std::string> descriptors;
    bool notifying = false;
};

class Bluez final : public Transport {
public:
    Bluez(std::string adapter, std::string name) : adapter_(std::string(bluez_path) + '/' + adapter), name_(std::move(name)) {
        std::promise<void> ready;
        auto started = ready.get_future();
        thread_ = std::thread(&Bluez::thread_main, this, std::move(ready));
        try { started.get(); }
        catch (...) { thread_.join(); throw; }
    }

    ~Bluez() override {
        g_main_context_invoke(context_, [](void* data) -> gboolean {
            g_main_loop_quit(static_cast<Bluez*>(data)->loop_);
            return G_SOURCE_REMOVE;
        }, this);
        thread_.join();
    }

    bool keyboard(const Keyboard& report) override {
        std::lock_guard lock(mutex_);
        auto& inactive = attributes_.at(mode_ ? boot_keyboard_ : keyboard_);
        if (std::any_of(inactive.value.begin(), inactive.value.end(), [](uint8_t b) { return b != 0; }))
            emit(mode_ ? boot_keyboard_ : keyboard_, Keyboard{});
        return emit(mode_ ? keyboard_ : boot_keyboard_, report);
    }

    bool mouse(const Mouse& report) override {
        std::lock_guard lock(mutex_);
        return (mode_ || report[0] == 0) && emit(mouse_, report);
    }

    Json status() override {
        std::lock_guard lock(mutex_);
        const bool running = running_ && !g_dbus_connection_is_closed(bus_);
        return {{"running", running}, {"keyboard", running && attributes_.at(mode_ ? keyboard_ : boot_keyboard_).notifying},
                {"boot_keyboard", running && attributes_.at(boot_keyboard_).notifying},
                {"mouse", running && attributes_.at(relative_mouse_).notifying},
                {"boot_mouse", running && attributes_.at(boot_mouse_).notifying},
                {"absolute_mouse", running && mode_ && attributes_.at(mouse_).notifying},
                {"protocol_mode", mode_ ? "report" : "boot"}};
    }

private:
    template<size_t N>
    bool emit(const std::string& path, const std::array<uint8_t, N>& report) {
        auto& attr = attributes_.at(path);
        if (!running_ || !attr.notifying) return false;
        attr.value.assign(report.begin(), report.end());
        GVariantBuilder changed;
        g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&changed, "{sv}", "Value", byte_array(report.data(), report.size()));
        return g_dbus_connection_emit_signal(bus_, nullptr, path.c_str(), props, "PropertiesChanged",
            g_variant_new("(s@a{sv}@as)", characteristic, g_variant_builder_end(&changed), strings({})), nullptr);
    }

    void build_attributes() {
        const std::string hid = std::string(root) + "/service0";
        const std::string dis = std::string(root) + "/service1";
        const std::string battery = std::string(root) + "/service2";
        attributes_.emplace(hid, Attribute{service, uuid("1812"), {}, {}, {}, {}});
        attributes_.emplace(dis, Attribute{service, uuid("180a"), {}, {}, {}, {}});
        attributes_.emplace(battery, Attribute{service, uuid("180f"), {}, {}, {}, {}});
        auto add = [&](const std::string& parent, int index, const char* id, std::vector<std::string> flags,
                       std::vector<uint8_t> bytes) {
            const auto path = parent + "/char" + std::to_string(index);
            attributes_.emplace(path, Attribute{characteristic, uuid(id), parent, std::move(flags), std::move(bytes), {}});
            return path;
        };
        auto reference = [&](const std::string& path, uint8_t id, uint8_t type) {
            const auto desc = path + "/desc0";
            attributes_.emplace(desc, Attribute{descriptor, uuid("2908"), path, {"encrypt-read"}, {id, type}, {}});
            attributes_.at(path).descriptors.push_back(desc);
        };
        const std::vector<std::string> notify{"encrypt-read", "notify", "encrypt-notify"};
        add(hid, 0, "2a4a", {"encrypt-read"}, {0x11, 0x01, 0x00, 0x02});
        add(hid, 1, "2a4b", {"encrypt-read"}, report_map());
        protocol_ = add(hid, 2, "2a4e", {"encrypt-read", "encrypt-write", "write-without-response"}, {1});
        add(hid, 3, "2a4c", {"write-without-response", "encrypt-write"}, {});
        keyboard_ = add(hid, 4, "2a4d", notify, std::vector<uint8_t>(8));
        relative_mouse_ = add(hid, 5, "2a4d", notify, std::vector<uint8_t>(4));
        mouse_ = add(hid, 6, "2a4d", notify, std::vector<uint8_t>(5));
        const auto led = add(hid, 7, "2a4d", {"encrypt-read", "encrypt-write", "write", "write-without-response"}, {0});
        reference(keyboard_, 1, 1);
        reference(relative_mouse_, 2, 1);
        reference(mouse_, 3, 1);
        reference(led, 1, 2);
        boot_keyboard_ = add(hid, 8, "2a22", notify, std::vector<uint8_t>(8));
        boot_mouse_ = add(hid, 9, "2a33", notify, std::vector<uint8_t>(3));
        add(hid, 10, "2a32", {"encrypt-write", "write", "write-without-response"}, {0});
        add(dis, 0, "2a50", {"encrypt-read"}, {0x02, 0x6b, 0x1d, 0x01, 0x00, 0x01, 0x00});
        add(battery, 0, "2a19", {"encrypt-read"}, {100});
    }

    GVariant* property(const std::string& path, const char* name) {
        const std::string_view key(name);
        if (path == adv_path) {
            if (key == "Type") return g_variant_new_string("peripheral");
            if (key == "ServiceUUIDs") return strings({"1812"});
            if (key == "LocalName") return g_variant_new_string(name_.c_str());
            if (key == "Appearance") return g_variant_new_uint16(0x03c0);
            if (key == "Discoverable") return g_variant_new_boolean(true);
            return nullptr;
        }
        const auto& attr = attributes_.at(path);
        if (key == "UUID") return g_variant_new_string(attr.uuid.c_str());
        if (key == "Primary") return g_variant_new_boolean(true);
        if (key == "Service" || key == "Characteristic") return g_variant_new_object_path(attr.parent.c_str());
        if (key == "Flags") return strings(attr.flags);
        if (key == "Descriptors") return strings(attr.descriptors, true);
        if (key == "Value") return byte_array(attr.value.data(), attr.value.size());
        if (key == "Notifying") return g_variant_new_boolean(attr.notifying);
        return nullptr;
    }

    GVariant* managed_objects() {
        GVariantBuilder list;
        g_variant_builder_init(&list, G_VARIANT_TYPE("a{oa{sa{sv}}}"));
        for (const auto& [path, attr] : attributes_) {
            GVariantBuilder interfaces, properties;
            g_variant_builder_init(&interfaces, G_VARIANT_TYPE("a{sa{sv}}"));
            g_variant_builder_init(&properties, G_VARIANT_TYPE("a{sv}"));
            const auto* info = g_dbus_node_info_lookup_interface(introspection_, attr.iface);
            for (auto p = info->properties; p && *p; ++p)
                g_variant_builder_add(&properties, "{sv}", (*p)->name, property(path, (*p)->name));
            g_variant_builder_add(&interfaces, "{s@a{sv}}", attr.iface, g_variant_builder_end(&properties));
            g_variant_builder_add(&list, "{o@a{sa{sv}}}", path.c_str(), g_variant_builder_end(&interfaces));
        }
        return g_variant_new("(@a{oa{sa{sv}}})", g_variant_builder_end(&list));
    }

    void method(const char* sender, const char* path, const char* iface, const char* method_name,
                GVariant* parameters, GDBusMethodInvocation* result) {
        std::lock_guard lock(mutex_);
        if (!sender || owner_ != sender) {
            g_dbus_method_invocation_return_dbus_error(result, "org.bluez.Error.NotPermitted", "BlueZ only");
            return;
        }
        const std::string_view role(iface), command(method_name);
        if (role == objects) {
            g_dbus_method_invocation_return_value(result, managed_objects());
        } else if (role == advertisement || role == agent) {
            if (role == advertisement && command == "Release") running_ = false;
            if (role == agent && (command == "DisplayPinCode" || command == "DisplayPasskey" || command == "RequestConfirmation")) {
                Variant code(g_variant_get_child_value(parameters, 1), g_variant_unref);
                if (command == "DisplayPinCode") g_printerr("BLE PIN: %s\n", g_variant_get_string(code.get(), nullptr));
                else g_printerr("BLE passkey: %06u\n", g_variant_get_uint32(code.get()));
            }
            g_dbus_method_invocation_return_value(result, nullptr);
        } else {
            auto& attr = attributes_.at(path);
            if (command == "ReadValue") {
                Variant options(g_variant_get_child_value(parameters, 0), g_variant_unref);
                guint16 offset = 0;
                g_variant_lookup(options.get(), "offset", "q", &offset);
                if (offset > attr.value.size()) {
                    g_dbus_method_invocation_return_dbus_error(result, "org.bluez.Error.InvalidOffset", "invalid read offset");
                    return;
                }
                const auto* start = attr.value.empty() ? nullptr : attr.value.data() + offset;
                g_dbus_method_invocation_return_value(result, g_variant_new("(@ay)", byte_array(start, attr.value.size() - offset)));
            } else if (command == "WriteValue") {
                if (std::none_of(attr.flags.begin(), attr.flags.end(), [](const auto& flag) { return flag.find("write") != std::string::npos; })) {
                    g_dbus_method_invocation_return_dbus_error(result, "org.bluez.Error.NotPermitted", "read only");
                    return;
                }
                Variant v(g_variant_get_child_value(parameters, 0), g_variant_unref);
                gsize size = 0;
                const auto* data = static_cast<const uint8_t*>(g_variant_get_fixed_array(v.get(), &size, 1));
                if (protocol_ == path) {
                    if (size != 1 || data[0] > 1) {
                        g_dbus_method_invocation_return_dbus_error(result, "org.bluez.Error.Failed", "invalid HID protocol mode");
                        return;
                    }
                    mode_ = data[0];
                }
                if (size) attr.value.assign(data, data + size);
                else attr.value.clear();
                g_dbus_method_invocation_return_value(result, nullptr);
            } else {
                if (std::find(attr.flags.begin(), attr.flags.end(), "notify") == attr.flags.end()) {
                    g_dbus_method_invocation_return_dbus_error(result, "org.bluez.Error.NotSupported", "notifications unavailable");
                    return;
                }
                attr.notifying = command == "StartNotify";
                g_dbus_method_invocation_return_value(result, nullptr);
            }
        }
    }

    Variant call(const char* connection, const std::string& path, const char* iface, const char* method,
                 GVariant* args, int timeout = 3000) {
        struct Reply { GMainLoop* loop; GVariant* result = nullptr; GError* error = nullptr; };
        Reply reply{g_main_loop_new(context_, false)};
        g_dbus_connection_call(bus_, connection, path.c_str(), iface, method, args, nullptr,
            G_DBUS_CALL_FLAGS_NONE, timeout, nullptr, [](GObject* source, GAsyncResult* result, gpointer data) {
                auto& reply = *static_cast<Reply*>(data);
                reply.result = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &reply.error);
                g_main_loop_quit(reply.loop);
            }, &reply);
        g_main_loop_run(reply.loop);
        g_main_loop_unref(reply.loop);
        if (!reply.result) throw dbus_error(method, reply.error);
        return Variant(reply.result, g_variant_unref);
    }

    void export_object(const std::string& path, const char* iface) {
        static const GDBusInterfaceVTable table{
            [](auto*, const gchar* sender, const gchar* path, const gchar* iface, const gchar* method,
               GVariant* args, GDBusMethodInvocation* result, gpointer data) {
                static_cast<Bluez*>(data)->method(sender, path, iface, method, args, result);
            },
            [](auto*, const gchar*, const gchar* path, const gchar*, const gchar* name, GError**, gpointer data) -> GVariant* {
                auto& self = *static_cast<Bluez*>(data);
                std::lock_guard lock(self.mutex_);
                return self.property(path, name);
            }, nullptr, {nullptr}
        };
        GError* error = nullptr;
        const auto id = g_dbus_connection_register_object(bus_, path.c_str(),
            g_dbus_node_info_lookup_interface(introspection_, iface), &table, this, nullptr, &error);
        if (!id) throw dbus_error("export " + path, error);
        exports_.push_back(id);
    }

    void thread_main(std::promise<void> ready) {
        context_ = g_main_context_new();
        g_main_context_push_thread_default(context_);
        loop_ = g_main_loop_new(context_, false);
        std::map<std::string, Variant> original;
        bool registered_agent = false, registered_gatt = false, registered_adv = false;
        guint owner_watch = 0;
        std::exception_ptr startup_error;
        try {
            GError* error = nullptr;
            bus_ = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &error);
            if (!bus_) throw dbus_error("system bus", error);
            g_dbus_connection_set_exit_on_close(bus_, false);
            auto owner = call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetNameOwner", g_variant_new("(s)", bluez));
            const char* name = nullptr;
            g_variant_get(owner.get(), "(&s)", &name);
            owner_ = name;
            owner_watch = g_dbus_connection_signal_subscribe(bus_, "org.freedesktop.DBus",
                "org.freedesktop.DBus", "NameOwnerChanged", "/org/freedesktop/DBus", bluez,
                G_DBUS_SIGNAL_FLAGS_NONE, [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*,
                                             GVariant* parameters, gpointer data) {
                    auto& self = *static_cast<Bluez*>(data);
                    const gchar* next = nullptr;
                    g_variant_get_child(parameters, 2, "&s", &next);
                    std::lock_guard lock(self.mutex_);
                    if (self.owner_ == next) return;
                    self.running_ = false;
                    for (auto& item : self.attributes_) item.second.notifying = false;
                }, this, nullptr);
            introspection_ = g_dbus_node_info_new_for_xml(introspection, &error);
            if (!introspection_) throw dbus_error("GATT introspection", error);
            build_attributes();
            export_object(root, objects);
            for (const auto& [path, attr] : attributes_) export_object(path, attr.iface);
            export_object(adv_path, advertisement);
            export_object(agent_path, agent);
            for (const char* key : {"Powered", "Pairable", "Discoverable", "Alias"}) {
                auto response = call(bluez, adapter_, props, "Get", g_variant_new("(ss)", adapter_iface, key));
                GVariant* prior = nullptr;
                g_variant_get(response.get(), "(v)", &prior);
                original.emplace(key, Variant(prior, g_variant_unref));
                auto* value = std::string_view(key) == "Alias" ? g_variant_new_string(name_.c_str()) : g_variant_new_boolean(true);
                call(bluez, adapter_, props, "Set", g_variant_new("(ssv)", adapter_iface, key, value));
            }
            call(bluez, bluez_path, agent_manager, "RegisterAgent", g_variant_new("(os)", agent_path.c_str(), "DisplayOnly"));
            registered_agent = true;
            call(bluez, bluez_path, agent_manager, "RequestDefaultAgent", g_variant_new("(o)", agent_path.c_str()));
            call(bluez, adapter_, gatt_manager, "RegisterApplication", g_variant_new("(o@a{sv})", root, g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0)));
            registered_gatt = true;
            call(bluez, adapter_, adv_manager, "RegisterAdvertisement", g_variant_new("(o@a{sv})", adv_path.c_str(), g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0)));
            registered_adv = true;
            {
                std::lock_guard lock(mutex_);
                running_ = true;
            }
            ready.set_value();
            g_main_loop_run(loop_);
        } catch (...) { startup_error = std::current_exception(); }

        {
            std::lock_guard lock(mutex_);
            running_ = false;
        }
        if (bus_) {
            if (owner_watch) g_dbus_connection_signal_unsubscribe(bus_, owner_watch);
            auto cleanup = [&](const std::string& path, const char* iface, const char* method, GVariant* args) {
                try { call(bluez, path, iface, method, args, 800); }
                catch (const std::exception& error) { g_printerr("BLE cleanup: %s\n", error.what()); }
            };
            if (registered_adv) cleanup(adapter_, adv_manager, "UnregisterAdvertisement", g_variant_new("(o)", adv_path.c_str()));
            if (registered_gatt) cleanup(adapter_, gatt_manager, "UnregisterApplication", g_variant_new("(o)", root));
            if (registered_agent) cleanup(bluez_path, agent_manager, "UnregisterAgent", g_variant_new("(o)", agent_path.c_str()));
            for (const auto* key : {"Alias", "Discoverable", "Pairable", "Powered"}) {
                const auto it = original.find(key);
                if (it != original.end()) cleanup(adapter_, props, "Set", g_variant_new("(ssv)", adapter_iface, key, it->second.get()));
            }
            for (auto id : exports_) g_dbus_connection_unregister_object(bus_, id);
            g_object_unref(bus_);
        }
        if (introspection_) g_dbus_node_info_unref(introspection_);
        g_main_loop_unref(loop_);
        g_main_context_pop_thread_default(context_);
        g_main_context_unref(context_);
        if (startup_error) ready.set_exception(startup_error);
    }

    const std::string adapter_, name_;
    std::string owner_, keyboard_, mouse_, relative_mouse_, boot_keyboard_, boot_mouse_, protocol_;
    std::map<std::string, Attribute> attributes_;
    std::vector<guint> exports_;
    std::mutex mutex_;
    bool running_ = false;
    bool mode_ = true;
    std::thread thread_;
    GDBusConnection* bus_ = nullptr;
    GDBusNodeInfo* introspection_ = nullptr;
    GMainContext* context_ = nullptr;
    GMainLoop* loop_ = nullptr;
};

} // namespace

std::unique_ptr<Transport> bluez_transport(const std::string& adapter, const std::string& name) {
    return std::make_unique<Bluez>(adapter, name);
}

} // namespace pi
