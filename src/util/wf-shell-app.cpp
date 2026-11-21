#include "wf-shell-app.hpp"
#include <glibmm/main.h>
#include <sys/inotify.h>
#include <gdk/gdkwayland.h>
#include <algorithm>
#include <iostream>
#include <filesystem>
#include <memory>
#include <wayfire/config/file.hpp>

#include <unistd.h>

std::string WayfireShellApp::get_config_file()
{
    if (cmdline_config.has_value())
    {
        return cmdline_config.value();
    }

    std::string config_dir;

    char *config_home = getenv("XDG_CONFIG_HOME");
    if (config_home == NULL)
    {
        config_dir = std::string(getenv("HOME")) + "/.config";
    } else
    {
        config_dir = std::string(config_home);
    }

    return config_dir + "/wf-shell.ini";
}

std::string WayfireShellApp::get_css_config_dir()
{
    if (cmdline_css.has_value())
    {
        return cmdline_config.value();
    }

    std::string config_dir;

    char *config_home = getenv("XDG_CONFIG_HOME");
    if (config_home == NULL)
    {
        config_dir = std::string(getenv("HOME")) + "/.config";
    } else
    {
        config_dir = std::string(config_home);
    }

    auto css_directory = config_dir + "/wf-shell/css/";
    /* Ensure it exists */
    bool created = std::filesystem::create_directories(css_directory);
    if (created)
    {
        std::string default_css = (std::string)RESOURCEDIR + "/css/default.css";
        std::string destination = css_directory + "default.css";
        if (std::filesystem::exists(default_css))
        {
            std::filesystem::copy(default_css, destination);
        }
    }

    return css_directory;
}

bool WayfireShellApp::parse_cfgfile(const Glib::ustring & option_name,
    const Glib::ustring & value, bool has_value)
{
    std::cout << "Using custom config file " << value << std::endl;
    cmdline_config = value;
    return true;
}

bool WayfireShellApp::parse_cssfile(const Glib::ustring & option_name,
    const Glib::ustring & value, bool has_value)
{
    std::cout << "Using custom css directory " << value << std::endl;
    cmdline_css = value;
    return true;
}

#define INOT_BUF_SIZE (1024 * sizeof(inotify_event))
char buf[INOT_BUF_SIZE];

static void do_reload_css(WayfireShellApp *app)
{
    app->on_css_reload();
    inotify_add_watch(app->inotify_css_fd,
        app->get_css_config_dir().c_str(),
        IN_CREATE | IN_MODIFY | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE);
}

/* Reload file and add next inotify watch */
static void do_reload_config(WayfireShellApp *app)
{
    wf::config::load_configuration_options_from_file(
        app->config, app->get_config_file());
    app->on_config_reload();
    inotify_add_watch(app->inotify_fd, app->get_config_file().c_str(), IN_MODIFY);
}

/* Handle inotify event */
static bool handle_inotify_event(WayfireShellApp *app, Glib::IOCondition cond)
{
    /* read, but don't use */
    read(app->inotify_fd, buf, INOT_BUF_SIZE);
    do_reload_config(app);

    return true;
}

static bool handle_css_inotify_event(WayfireShellApp *app, Glib::IOCondition cond)
{
    /* read, but don't use */
    read(app->inotify_css_fd, buf, INOT_BUF_SIZE);
    do_reload_css(app);

    return true;
}

static void registry_add_object(void *data, struct wl_registry *registry,
    uint32_t name, const char *interface, uint32_t version)
{
    auto app = static_cast<WayfireShellApp*>(data);
    if (strcmp(interface, zwf_shell_manager_v2_interface.name) == 0)
    {
        app->wf_shell_manager = (zwf_shell_manager_v2*)wl_registry_bind(registry, name,
            &zwf_shell_manager_v2_interface, std::min(version, 2u));
    }
}

static void registry_remove_object(void *data, struct wl_registry *registry,
    uint32_t name)
{}

static struct wl_registry_listener registry_listener =
{
    &registry_add_object,
    &registry_remove_object
};

void WayfireShellApp::on_activate()
{
    app->hold();

    // load wf-shell if available
    auto gdk_display = gdk_display_get_default();
    auto wl_display  = gdk_wayland_display_get_wl_display(gdk_display);
    if (!wl_display)
    {
        std::cerr << "Failed to connect to wayland display!" <<
            " Are you sure you are running a wayland compositor?" << std::endl;
        std::exit(-1);
    }

    wl_registry *registry = wl_display_get_registry(wl_display);
    wl_registry_add_listener(registry, &registry_listener, this);
    wl_display_roundtrip(wl_display);

    std::vector<std::string> xmldirs(1, METADATA_DIR);

    // setup config
    this->config = wf::config::build_configuration(
        xmldirs, SYSCONF_DIR "/wayfire/wf-shell-defaults.ini",
        get_config_file());

    inotify_fd = inotify_init();
    do_reload_config(this);
    inotify_css_fd = inotify_init();
    do_reload_css(this);

    Glib::signal_io().connect(
        sigc::bind<0>(&handle_inotify_event, this),
        inotify_fd, Glib::IO_IN | Glib::IO_HUP);
    Glib::signal_io().connect(
        sigc::bind<0>(&handle_css_inotify_event, this),
        inotify_css_fd, Glib::IO_IN | Glib::IO_HUP);

    // Hook up monitor tracking. Removals are handled immediately; additions
    // go through the debounced full-list resync (see output_list_updated),
    // so panels are only (re)created after the compositor's monitor churn
    // has settled into a usable state.
    auto display = Gdk::Display::get_default();
    display->signal_monitor_added().connect_notify(
        [=] (const GMonitor& monitor)
    {
        this->output_list_updated();
    });
    display->signal_monitor_removed().connect_notify(
        [=] (const GMonitor& monitor)
    {
        this->rem_output(monitor);
        this->output_list_updated();
    });

    // initial monitors
    int num_monitors = display->get_n_monitors();
    for (int i = 0; i < num_monitors; i++)
    {
        add_output(display->get_monitor(i));
    }
}

/* GDK3 adaptation of upstream gtk4's sanity_check_outputs(): a freshly
 * (re)created output may not have settled yet - upstream checks for the
 * connector name (not available in GDK 3.24), here we require that every
 * monitor already reports valid geometry before we signal it to the apps. */
bool WayfireShellApp::sanity_check_outputs()
{
    auto display = Gdk::Display::get_default();

    for (int i = 0; i < display->get_n_monitors(); i++)
    {
        Gdk::Rectangle geom;
        display->get_monitor(i)->get_geometry(geom);
        if ((geom.get_width() <= 0) || (geom.get_height() <= 0))
        {
            return false;
        }
    }

    return true;
}

/* Backport of upstream gtk4 commit 4065566 ("shell: debounce monitor
 * list changes until it settles in a usable state. Fixes crashes for
 * hotplug and tty switch"): react to monitor events by re-syncing the
 * whole list once it settles, instead of creating/destroying panels
 * synchronously inside GDK's wayland message dispatch.
 *
 * On a tty switch (or a quick plug/unplug) wayfire tears down and
 * recreates every output back to back. Building a panel in the middle of
 * that burst talks to compositor objects that are already gone (zwf_output_v2
 * and its hotspots), and the compositor kills us with a protocol error
 * ("Error reading events from display: Invalid argument"). */
void WayfireShellApp::output_list_updated()
{
    // A panel's show_all() does a synchronous wayland roundtrip (inside
    // gtk-layer-shell), which dispatches queued monitor events. Those
    // re-entrant calls must not recurse into the sync while a panel is
    // being created or destroyed; mark that another pass is needed.
    if (syncing_outputs)
    {
        recheck_outputs = true;
        return;
    }

    debounce_monitor_hotplug.disconnect();

    if (!sanity_check_outputs())
    {
        // The list is still in flux; retry once it settles again.
        debounce_monitor_hotplug = Glib::signal_idle().connect([this] ()
        {
            output_list_updated();
            return false;
        });
        return;
    }

    syncing_outputs = true;

    auto display = Gdk::Display::get_default();

    // Drop outputs that GDK already removed. Their wl_output can be
    // destroyed while the roundtrip of a panel we are creating is in
    // flight, i.e. between the monitor_added and monitor_removed events
    // being processed; reconcile here instead of trusting the event
    // order.
    for (auto it = monitors.begin(); it != monitors.end();)
    {
        bool present = false;
        for (int i = 0; i < display->get_n_monitors(); i++)
        {
            if (display->get_monitor(i) == it->get()->monitor)
            {
                present = true;
                break;
            }
        }

        if (!present)
        {
            handle_output_removed(it->get());
            it = monitors.erase(it);
            m_monitor_list_changed.emit();
        } else
        {
            ++it;
        }
    }

    // Create whatever is missing (add_output() is idempotent, so this
    // never duplicates a panel).
    for (int i = 0; i < display->get_n_monitors(); i++)
    {
        add_output(display->get_monitor(i));
    }

    syncing_outputs = false;

    if (recheck_outputs)
    {
        recheck_outputs = false;
        output_list_updated();
    }
}

void WayfireShellApp::add_output(GMonitor monitor)
{
    auto it = std::find_if(monitors.begin(), monitors.end(),
        [monitor] (auto& output) { return output->monitor == monitor; });

    if (it != monitors.end())
    {
        // We already have an entry for this output
        return;
    }

    monitors.push_back(
        std::make_unique<WayfireOutput>(monitor, this->wf_shell_manager));
    handle_new_output(monitors.back().get());
    m_monitor_list_changed.emit();
}

void WayfireShellApp::rem_output(GMonitor monitor)
{
    // Re-entrant removal during a sync pass: GDK dispatches queued
    // wl_output.destroy messages inside the roundtrip of a panel that is
    // still being created. Destroying that panel (and its widgets)
    // mid-creation crashes; defer to the next reconcile pass instead.
    if (syncing_outputs)
    {
        recheck_outputs = true;
        return;
    }

    auto it = std::find_if(monitors.begin(), monitors.end(),
        [monitor] (auto& output) { return output->monitor == monitor; });

    if (it != monitors.end())
    {
        // NOTE: do not use std::remove_if here! With more than one monitor,
        // remove_if move-assigns the surviving unique_ptrs over the removed
        // one, which *destroys* the removed WayfireOutput before the panel
        // is notified, and leaves `it` pointing to a moved-from (null)
        // unique_ptr. handle_output_removed() then got nullptr, the panel of
        // the removed output was never destroyed, and it kept using the freed
        // WayfireOutput (crash in zwf_output_v2_create_hotspot on console
        // switch-back). Always tear the panel down before the output.
        WayfireOutput *removed = it->get();
        handle_output_removed(removed);
        monitors.erase(it);
        m_monitor_list_changed.emit();
    }
}

WayfireShellApp::WayfireShellApp(int argc, char **argv)
{
    app = Gtk::Application::create(argc, argv, "",
        Gio::APPLICATION_HANDLES_COMMAND_LINE);
    app->signal_activate().connect_notify(
        sigc::mem_fun(this, &WayfireShellApp::on_activate));
    app->add_main_option_entry(
        sigc::mem_fun(this, &WayfireShellApp::parse_cfgfile),
        "config", 'c', "config file to use", "file");
    app->add_main_option_entry(
        sigc::mem_fun(this, &WayfireShellApp::parse_cssfile),
        "css", 's', "css style directory to use", "directory");

    // Activate app after parsing command line
    app->signal_command_line().connect_notify([=] (auto&)
    {
        app->activate();
    });
}

WayfireShellApp::~WayfireShellApp()
{
    debounce_monitor_hotplug.disconnect();
}

std::unique_ptr<WayfireShellApp> WayfireShellApp::instance;
WayfireShellApp& WayfireShellApp::get()
{
    return *instance;
}

void WayfireShellApp::run()
{
    app->run();
}

/* -------------------------- WayfireOutput --------------------------------- */
WayfireOutput::WayfireOutput(const GMonitor& monitor,
    zwf_shell_manager_v2 *zwf_manager)
{
    this->monitor = monitor;
    this->wo = gdk_wayland_monitor_get_wl_output(monitor->gobj());

    if (zwf_manager)
    {
        this->output =
            zwf_shell_manager_v2_get_wf_output(zwf_manager, this->wo);
    } else
    {
        this->output = nullptr;
    }
}

WayfireOutput::~WayfireOutput()
{
    if (this->output)
    {
        zwf_output_v2_destroy(this->output);
    }
}

sigc::signal<void()> WayfireOutput::toggle_menu_signal()
{
    return m_toggle_menu_signal;
}

sigc::signal<void()> WayfireShellApp::signal_monitor_list_changed()
{
    return m_monitor_list_changed;
}
