#ifndef BACKLIGHT_HPP
#define BACKLIGHT_HPP

#include <gtkmm.h>
#include <glibmm.h>
#include <memory>
#include <sigc++/connection.h>
#include <filesystem>
#include <thread>

#ifdef HAVE_DDCUTIL
extern "C" {
    #include <ddcutil_types.h>
    #include <ddcutil_c_api.h>
    #include <ddcutil_status_codes.h>
}
#endif

#include "wf-shell-app.hpp"
#include "widget.hpp"
#include "animated-scale.hpp"

class WayfireBacklight;

class WfLightControl : public Gtk::Box
{
  protected:
    WayfireAnimatedScale scale;
    /* The connector name ("eDP-1", "Type-C", ...) shown as a clickable
     * button. Mouse-wheel events over this button adjust the brightness of
     * this control's monitor (see on_name_scroll). */
    Gtk::Button name_button;
    WayfireBacklight *parent;

    bool on_name_scroll(GdkEventScroll *event);

    void update_parent_icon();

    WfOption<int> slider_length{"panel/light_slider_length"};

  public:
    WfLightControl(WayfireBacklight *parent);

    virtual std::string get_connector() = 0;
    virtual std::string get_name() = 0;
    WayfireBacklight *get_parent();

    // Detach from the parent widget without destroying the control itself:
    // callbacks queued on the main thread may still hold shared_ptrs to us
    // after the widget (and our parent) are gone; a detached control turns
    // into a harmless no-op until those references die.
    void invalidate();

    void set_scale_target_value(double value, bool popup = true);
    double get_scale_target_value();
    // a double from 0 to 1 for min to max
    virtual void set_brightness(double brightness) = 0;
    virtual double get_brightness() = 0;
};

class LightManager
{
  protected:
    LightManager()
    {}
    // managed widgets
    std::vector<WayfireBacklight*> widgets;

    virtual void catch_up_widget(WayfireBacklight *widget) = 0;
    virtual void strip_widget(WayfireBacklight *widget)    = 0;

  public:
    void add_widget(WayfireBacklight *widget);
    void rem_widget(WayfireBacklight *widget);
};

// singleton that monitors sysfs and calls the necessary functions
// monitors appearance and deletion of backlight devices
// and the brightness of each of them
class SysfsSurveillor : public LightManager
{
  private:
    SysfsSurveillor();
    void handle_inotify_events();
    bool check_perms(std::filesystem::path);
    void add_dev(std::filesystem::path);
    void rem_dev(std::filesystem::path);
    void catch_up_widget(WayfireBacklight *widget);
    void strip_widget(WayfireBacklight *widget);

    static inline std::unique_ptr<SysfsSurveillor> instance;

    int fd; // inotify file descriptor

    // stores the data that goes with the inotify watch descriptor (the int)
    // the controls are all the controls which represent this device, to be updated
    std::map<
        int,
        std::pair<
            std::filesystem::path,
            std::vector<std::shared_ptr<WfLightControl>>
        >
    > wd_to_path_controls;

    // watch descriptor for the /sys/class/backlight directory itself,
    // watched for IN_CREATE | IN_DELETE (devices appearing / disappearing)
    int wd_dir;

    // thread on which to run handle_inotify_event on loop
    std::thread inotify_thread;

  public:
    ~SysfsSurveillor();

    static SysfsSurveillor& get();
};

#ifdef HAVE_DDCUTIL
class DdcaSurveillor : public LightManager
{
  private:
    DdcaSurveillor();
    void catch_up_widget(WayfireBacklight *widget);
    void strip_widget(WayfireBacklight *widget);
    void schedule_rescan();
    void rescan_mccs_monitors();

    // coalescing flag for schedule_rescan()
    bool rescan_pending = false;

    // GDK monitor-list changes are our replacement for ddcutil's watcher
    // threads, which race with main-thread API calls and segfault on
    // monitor disconnect (same reason the gtk4 version dropped them).
    sigc::connection mon_list_conn;

    static inline std::unique_ptr<DdcaSurveillor> instance;

  public:
    ~DdcaSurveillor();

    std::map<DDCA_Display_Ref, std::vector<std::shared_ptr<WfLightControl>>> ref_to_controls;

    static DdcaSurveillor& get();
};
#endif

class WayfireBacklight : public WayfireWidget
{
  public:
    WayfireBacklight(WayfireOutput *output);
    virtual ~WayfireBacklight();

    void init(Gtk::HBox *container) override;
    std::unique_ptr<WayfireMenuButton> button;

    WfOption<double> scroll_sensitivity{"panel/light_scroll_sensitivity"};
    WfOption<bool> invert_scroll{"panel/light_invert_scroll"};
    WfOption<bool> popup_on_change{"panel/light_popup_on_change"};

    std::shared_ptr<WfLightControl> ctrl_this_display;

    std::vector<std::shared_ptr<WfLightControl>> controls;

    void check_set_popover_timeout();
    void cancel_popover_timeout();

    // Returns false if the control was rejected because another control for
    // the same connector is already present (ddcutil can report one monitor
    // under several display refs). Callers must only keep controls they were
    // told to keep.
    bool add_control(std::shared_ptr<WfLightControl> control);
    void rem_control(WfLightControl *control);

    void update_icon();

  private:
    WayfireOutput *output;

    Gtk::Image icon;
    Gtk::Popover *popover;
    Gtk::Box box;
    sigc::connection popover_timeout;

    WfOption<double> popup_timeout{"panel/light_popup_timeout"};
    WfOption<int> spacing{"panel/light_spacing"};
    WfOption<int> icon_size{"panel/light_icon_size"};

    bool on_popover_timeout(int timer);
};

#endif /* end of include guard: BACKLIGHT_HPP */
