#include <giomm.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <algorithm>
#include <chrono>
#include <mutex>
#include <map>
extern "C" {
#include <sys/inotify.h>
#include <unistd.h>
#include <errno.h>
}

#include "backlight.hpp"

// Tracks brightness writes that we performed ourselves (e.g. the user dragging
// a slider in the applet). When such a write makes the kernel emit an
// IN_CLOSE_WRITE event, we must NOT treat it as an "external" change: we still
// refresh every panel's bar/icon, but we don't pop the popover on the other
// panels (which would steal focus and block the ongoing drag). The flag lives
// for a short window because the inotify event arrives asynchronously, and is
// guarded by a mutex since it is touched from both the main and the inotify
// thread.
namespace
{
    std::mutex g_self_write_mutex;
    std::map<std::string, std::chrono::steady_clock::time_point> g_self_writes;

    void mark_self_write(const std::string& path)
    {
        std::lock_guard<std::mutex> lock(g_self_write_mutex);
        g_self_writes[path] = std::chrono::steady_clock::now();
    }

    bool consume_self_write(const std::string& path)
    {
        std::lock_guard<std::mutex> lock(g_self_write_mutex);
        auto it = g_self_writes.find(path);
        if (it == g_self_writes.end())
        {
            return false;
        }

        auto age = std::chrono::steady_clock::now() - it->second;
        g_self_writes.erase(it);
        return age < std::chrono::milliseconds(500);
    }
}

class WfLightSysfsControl : public WfLightControl
{
    // if we exist, it means we can just read/write, as the files and permissions
    // have already been checked and are being monitored with inotify

  protected:
    std::string path, connector_name;

    int get_max()
    {
        std::ifstream max_file(path + "/max_brightness");
        if (!max_file.is_open())
        {
            std::cerr << "Failed to get max brightness for device at " << path << '\n';
            return 0;
        }

        int max;
        max_file >> max;
        max_file.close();
        return max;
    }

  public:
    WfLightSysfsControl(WayfireBacklight *parent, std::string _path) : WfLightControl(parent)
    {
        path = _path;

        // this resolves to something of the sort :
        // /sys/devices/pciXXXX:XX/XXXX:XX:XX.X/XXXX:XX:XX.X/drm/cardX-<connector-name>/<name>
        // what we are interested in here is the connector name
        std::string realpath = std::filesystem::canonical(path).string();

        // the connector is the part after "cardX-" and before the next "/"
        auto card = realpath.find("/card");
        if (card != std::string::npos)
        {
            auto dash = realpath.find('-', card);
            if (dash != std::string::npos)
            {
                auto slash = realpath.find('/', dash);
                connector_name = realpath.substr(dash + 1,
                    (slash == std::string::npos) ? std::string::npos : slash - dash - 1);
            }
        }

        scale.set_target_value(get_brightness());

        // label the control with the connector (e.g. "eDP-1"); fall back to the
        // sysfs device name if the connector could not be parsed from the path
        if (connector_name.empty())
        {
            connector_name = std::filesystem::path(path).filename().string();
        }

        name_button.set_label(get_name());
    }

    std::string get_connector() override
    {
        return connector_name;
    }

    std::string get_name() override
    {
        return connector_name;
    }

    void set_brightness(double brightness) override
    {
        // mark this as a self-induced write before touching the file, so the
        // resulting inotify event updates bars without popping other popovers
        mark_self_write(path);

        std::ofstream b_file(path + "/brightness");
        if (!b_file.is_open())
        {
            std::cerr << "Failed to open brightness for device at " << path << '\n';
            return;
        }

        // something of the sort avoids formatting issues with locales
        b_file << std::to_string((int)(brightness * (double)get_max()));
        if (b_file.fail())
        {
            std::cerr << "Failed to write brightness for device at " << path << '\n';
            return;
        }

        parent->cancel_popover_timeout();
        update_parent_icon();
    }

    double get_brightness() override
    {
        std::ifstream b_file(path + "/brightness");
        if (!b_file.is_open())
        {
            std::cerr << "Failed to get brightness for device at " << path << '\n';
            return 0;
        }

        int brightness, max;
        b_file >> brightness;
        b_file.close();
        max = get_max();
        if (max <= 0)
        {
            return 0;
        }

        return (double)brightness / (double)max;
    }
};

// some systems don't have permissions to write there and use the
// SetBrightness dbus method of systemd-logind
class WfLightSysfsDbusSystemdControl : public WfLightSysfsControl
{
  private:
    Glib::RefPtr<Gio::DBus::Connection> connection;
    std::string session_path, name;

  public:
    WfLightSysfsDbusSystemdControl(WayfireBacklight *parent, std::string _path) :
        WfLightSysfsControl(parent, _path)
    {
        connection = Gio::DBus::Connection::get_sync(Gio::DBus::BusType::BUS_TYPE_SYSTEM);
        auto result = connection->call_sync(
            "/org/freedesktop/login1",
            "org.freedesktop.login1.Manager",
            "GetSessionByPID",
            Glib::VariantContainerBase::create_tuple({
            Glib::Variant<guint32>::create(static_cast<guint32>(getpid()))
        }),
            "org.freedesktop.login1");

        Glib::Variant<Glib::DBusObjectPathString> dbus_path;
        result.get_child(dbus_path, 0);
        session_path = dbus_path.get();

        // /sys/class/backlight/ is constant, so 21
        name = path.substr(std::string("/sys/class/backlight/").size());
    }

    void set_brightness(double brightness) override
    {
        // systemd-logind will write the sysfs file for us; treat the resulting
        // inotify event as self-induced so other panels don't pop their popover
        mark_self_write(path);

        auto params = Glib::VariantContainerBase::create_tuple({
            Glib::Variant<Glib::ustring>::create("backlight"),
            Glib::Variant<Glib::ustring>::create(name),
            Glib::Variant<guint32>::create(brightness * (double)get_max())
        });

        connection->call_sync(
            session_path, // object path
            "org.freedesktop.login1.Session", // interface
            "SetBrightness", // method
            params,
            "org.freedesktop.login1" // bus name
        );

        parent->cancel_popover_timeout();
        update_parent_icon();
    }
};

SysfsSurveillor::SysfsSurveillor()
{
    fd = inotify_init();
    if (fd == -1)
    {
        std::cerr << "Light widget: initialisation of inotify on sysfs failed.\n";
        return;
    }

    const auto path = "/sys/class/backlight";

    // a single watch on the directory covers both creations and deletions
    wd_dir = inotify_add_watch(fd, path, IN_CREATE | IN_DELETE);
    if (wd_dir == -1)
    {
        std::cerr << "Light widget: failed to watch " << path << ".\n";
        return;
    }

    // look for present integrated backlights
    for (const auto& entry : std::filesystem::directory_iterator(path))
    {
        add_dev(entry.path());
    }

    inotify_thread = std::thread(&SysfsSurveillor::handle_inotify_events, this);
}

SysfsSurveillor::~SysfsSurveillor()
{
    // clean up inotify: closing the fd unblocks and terminates the reader thread
    if (fd != -1)
    {
        close(fd);
        fd = -1;
    }

    if (inotify_thread.joinable())
    {
        inotify_thread.join();
    }

    // remove controls from every widget
    for (auto& widget : widgets)
    {
        strip_widget(widget);
    }
}

void SysfsSurveillor::handle_inotify_events()
{
    // according to the inotify man page, aligning as such ensures
    // proper function and avoids performance loss for "some systems"
    char buf[2048] __attribute__((aligned(__alignof__(struct inotify_event))));
    const struct inotify_event *event;
    ssize_t size;

    for (;;)
    {
        // read, which will block until the next inotify event
        size = read(fd, buf, sizeof(buf));
        if (size == -1)
        {
            if (errno == EINTR)
            {
                continue;
            }

            // fd was closed (shutdown) or a real error: stop the loop
            break;
        }

        for (char *ptr = buf; ptr < buf + size;
            ptr += sizeof(struct inotify_event) + event->len)
        {
            event = (const struct inotify_event*)ptr;

            // a registered brightness file was changed
            if (event->mask & IN_CLOSE_WRITE)
            {
                // look for the watch descriptor
                if (wd_to_path_controls.find(event->wd) != wd_to_path_controls.end())
                {
                    // update every control
                    auto controls = wd_to_path_controls[event->wd].second;
                    // a write we made ourselves must not pop the popover on the
                    // other panels; an external change (e.g. the "light" CLI)
                    // should notify every panel.
                    bool popup = !consume_self_write(wd_to_path_controls[event->wd].first.string());
                    Glib::signal_idle().connect_once([controls, popup] ()
                    {
                        for (auto control : controls)
                        {
                            control->set_scale_target_value(control->get_brightness(), popup);
                        }
                    });
                }
            }

            // metadata changed, so maybe permissions
            if (event->mask & IN_ATTRIB)
            {
                if (wd_to_path_controls.find(event->wd) != wd_to_path_controls.end())
                {
                    // get the path without which file, just the directory
                    auto path = wd_to_path_controls[event->wd].first;

                    // only recheck if the permissions to brightness or max_brightness changed
                    if ((std::string(event->name) == (path.string() + "/brightness")) ||
                        (std::string(event->name) == (path.string() + "/max_brightness")))
                    {
                        // if we cannot do what's needed on the device, remove it
                        if (!check_perms(path))
                        {
                            Glib::signal_idle().connect_once([this, path] ()
                            {
                                rem_dev(path);
                            });
                        }
                    }
                }
            }

            // a backlight device appeared
            if ((event->mask & IN_CREATE) && (wd_dir == event->wd) && event->len)
            {
                std::string name = event->name;
                Glib::signal_idle().connect_once([this, name] ()
                {
                    add_dev(std::filesystem::path("/sys/class/backlight") / name);
                });
            }

            // a backlight device was removed
            if ((event->mask & IN_DELETE) && (wd_dir == event->wd) && event->len)
            {
                std::string name = event->name;
                Glib::signal_idle().connect_once([this, name] ()
                {
                    rem_dev(std::filesystem::path("/sys/class/backlight") / name);
                });
            }
        }
    }
}

bool SysfsSurveillor::check_perms(std::filesystem::path path)
{
    // those are the two files we are interested in,
    // brightness for reading / setting the value (0 to max),
    // and max_brightness for getting the maximum value for this device.
    // we need to be able to read max_brightness and write to brightness.
    const std::filesystem::path max_b_path = path.string() + "/max_brightness";
    const std::filesystem::path b_path     = path.string() + "/brightness";

    if (access(max_b_path.c_str(), R_OK))
    {
        std::cerr << "Cannot read max_brightness for " << path << ", ignoring.\n";
        return false;
    }

    if (access(b_path.c_str(), R_OK))
    {
        std::cerr << "Cannot read brightness for " << path << ", ignoring.\n";
        return false;
    }

    return true;
}

void SysfsSurveillor::add_dev(std::filesystem::path path)
{
    if (!check_perms(path))
    {
        return;
    }

    // create a watch descriptor on the device directory
    int wd = inotify_add_watch(fd, path.string().c_str(), IN_CLOSE_WRITE | IN_ATTRIB);
    if (wd == -1)
    {
        std::cerr << "Light widget: failed to register inotify watch descriptor.\n";
        return;
    }

    wd_to_path_controls.insert({wd, {path, {}}});

    // create a control for each widget, and insert it in the vector we just created
    for (auto widget : widgets)
    {
        std::shared_ptr<WfLightSysfsControl> control;
        if (access((std::string(path) + "/brightness").c_str(), W_OK))
        {
            control = std::make_shared<WfLightSysfsDbusSystemdControl>(widget, path);
        } else
        {
            control = std::make_shared<WfLightSysfsControl>(widget, path);
        }

        if (widget->add_control(control))
        {
            wd_to_path_controls[wd].second.push_back(control);
        }
    }
}

void SysfsSurveillor::rem_dev(std::filesystem::path path)
{
    // device was removed, we can remove the entire entry (wd path, controls)
    for (auto it = wd_to_path_controls.begin(); it != wd_to_path_controls.end(); ++it)
    {
        if (it->second.first == path)
        {
            auto& controls = it->second.second;
            for (auto& control : controls)
            {
                control->get_parent()->rem_control(control.get());
            }

            wd_to_path_controls.erase(it);
            return;
        }
    }
}

void SysfsSurveillor::catch_up_widget(WayfireBacklight *widget)
{
    // for each managed device, create a control and add it to the widget and keep track of it
    for (auto& it : wd_to_path_controls)
    {
        auto path = it.second.first;
        std::shared_ptr<WfLightSysfsControl> control;
        if (access((std::string(path) + "/brightness").c_str(), W_OK))
        {
            control = std::make_shared<WfLightSysfsDbusSystemdControl>(widget, path);
        } else
        {
            control = std::make_shared<WfLightSysfsControl>(widget, path);
        }

        if (widget->add_control(control))
        {
            it.second.second.push_back(control);
        }
    }
}

void SysfsSurveillor::strip_widget(WayfireBacklight *widget)
{
    for (auto& [wd, path_controls] : wd_to_path_controls)
    {
        auto& controls = path_controls.second;
        controls.erase(std::remove_if(controls.begin(), controls.end(),
            [widget] (const std::shared_ptr<WfLightControl>& c)
        {
            return c->get_parent() == widget;
        }),
            controls.end());
    }
}

SysfsSurveillor& SysfsSurveillor::get()
{
    if (!instance)
    {
        instance = std::unique_ptr<SysfsSurveillor>(new SysfsSurveillor());
    }

    return *instance;
}
