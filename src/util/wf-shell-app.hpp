#ifndef WF_SHELL_APP_HPP
#define WF_SHELL_APP_HPP

#include <set>
#include <string>
#include <wayfire/config/config-manager.hpp>

#include <gtkmm/application.h>
#include <gdkmm/monitor.h>

#include "wayfire-shell-unstable-v2-client-protocol.h"

using GMonitor = Glib::RefPtr<Gdk::Monitor>;
/**
 * Represents a single output
 */
struct WayfireOutput
{
    GMonitor monitor;
    wl_output *wo;
    zwf_output_v2 *output;
    sigc::signal<void()> toggle_menu_signal();
    sigc::signal<void()> m_toggle_menu_signal;

    WayfireOutput(const GMonitor& monitor, zwf_shell_manager_v2 *zwf_manager);
    ~WayfireOutput();
};

/**
 * A basic shell application.
 *
 * It is suitable for applications that need to show one or more windows
 * per monitor.
 */
class WayfireShellApp
{
  private:
    std::vector<std::unique_ptr<WayfireOutput>> monitors;

  protected:
    /** This should be initialized by the subclass in each program which uses
     * wf-shell-app */
    static std::unique_ptr<WayfireShellApp> instance;
    std::optional<std::string> cmdline_config;
    std::optional<std::string> cmdline_css;

    Glib::RefPtr<Gtk::Application> app;

    virtual void add_output(GMonitor monitor);
    virtual void rem_output(GMonitor monitor);

    /* Re-sync the whole monitor list, debounced until it settles in a
     * usable state. Backport of upstream gtk4 commit 4065566
     * ("shell: debounce monitor list changes until it settles in a usable
     * state. Fixes crashes for hotplug and tty switch"). */
    void output_list_updated();
    bool sanity_check_outputs();
    sigc::connection debounce_monitor_hotplug;

    /* Re-entrancy protection: a panel's show_all() performs a synchronous
     * wayland roundtrip (inside gtk-layer-shell) which dispatches queued
     * monitor events. While a sync pass is running, nested monitor events
     * only set recheck_outputs; the pass is repeated afterwards. */
    bool syncing_outputs = false;
    bool recheck_outputs = false;

    /* The following functions can be overridden in the shell implementation to
     * handle the events */
    virtual void on_activate();
    virtual bool parse_cfgfile(const Glib::ustring & option_name,
        const Glib::ustring & value, bool has_value);
    virtual bool parse_cssfile(const Glib::ustring & option_name,
        const Glib::ustring & value, bool has_value);
    virtual void handle_new_output(WayfireOutput *output)
    {}
    virtual void handle_output_removed(WayfireOutput *output)
    {}

  public:
    int inotify_fd;
    int inotify_css_fd;
    wf::config::config_manager_t config;
    zwf_shell_manager_v2 *wf_shell_manager = nullptr;

    /**
     * Emitted whenever the monitor list changed (an output was added or
     * removed). Widgets that keep per-monitor state outside the widget tree
     * (e.g. the ddcutil backlight surveillor) use this to resynchronize.
     */
    sigc::signal<void()> signal_monitor_list_changed();
    sigc::signal<void()> m_monitor_list_changed;

    WayfireShellApp(int argc, char **argv);
    virtual ~WayfireShellApp();

    virtual std::string get_config_file();
    virtual std::string get_css_config_dir();
    virtual void run();

    virtual void on_config_reload()
    {}

    virtual void on_css_reload()
    {}

    /**
     * WayfireShellApp is a singleton class.
     * Using this function, any part of the application can get access to the
     * shell app.
     */
    static WayfireShellApp& get();
};

#endif /* end of include guard: WF_SHELL_APP_HPP */
