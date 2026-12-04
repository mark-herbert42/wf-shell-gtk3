#include <ddcutil_types.h>
#include <ddcutil_c_api.h>
#include <ddcutil_status_codes.h>

#include <iostream>
#include <thread>
#include <algorithm>
#include <memory>
#include <set>
#include <vector>

#include "backlight.hpp"
#include "wf-shell-app.hpp"

#define VCP_BRIGHTNESS_CODE 0x10

void show_err(std::string location, DDCA_Status status)
{
    if (status && (status != DDCRC_OK))
    {
        std::cerr << location << " :" << ddca_rc_name(status) << " : " << ddca_rc_desc(status)
                  << "\n";
    }
}

namespace
{
    /* Some displays and most Type-C/HDMI adapters never answer the DDC
     * capability probe ddcutil uses to classify a display, so they end up in
     * the "invalid" list even though they do implement DDC/CI. For those,
     * assume the display is capable and read the brightness directly: if a
     * plausible level (0..100) comes back, we can control it. */
    bool probe_brightness(DDCA_Display_Ref ref)
    {
        DDCA_Status status;
        DDCA_Display_Info2 *info = nullptr;
        status = ddca_get_display_info2(ref, &info);
        if (status || (info == nullptr))
        {
            return false;
        }

        DDCA_Display_Handle handle;
        status = ddca_open_display2(info->dref, false, &handle);
        ddca_free_display_info2(info);
        if (status)
        {
            return false;
        }

        DDCA_Non_Table_Vcp_Value value;
        status = ddca_get_non_table_vcp_value(handle, VCP_BRIGHTNESS_CODE, &value);
        ddca_close_display(handle);
        if (status)
        {
            return false;
        }

        int current = value.sh << 8 | value.sl;
        return (current >= 0) && (current <= 100);
    }

    /* Every display we should show a slider for: the ones that passed ddcutil's
     * own DDC/CI check, plus the ones that failed it but answered the direct
     * brightness probe above. */
    std::vector<DDCA_Display_Ref> usable_display_refs()
    {
        std::vector<DDCA_Display_Ref> refs;
        std::set<DDCA_Display_Ref> passed_check;

        DDCA_Display_Info_List *list = NULL;
        ddca_get_display_info_list2(false, &list);
        for (int i = 0; i < list->ct; i++)
        {
            passed_check.insert(list->info[i].dref);
            refs.push_back(list->info[i].dref);
        }

        ddca_free_display_info_list(list);

        ddca_get_display_info_list2(true, &list);
        for (int i = 0; i < list->ct; i++)
        {
            auto ref = list->info[i].dref;
            if (passed_check.count(ref) == 0 && probe_brightness(ref))
            {
                refs.push_back(ref);
            }
        }

        ddca_free_display_info_list(list);
        return refs;
    }
}

class WfLightDdcaControl : public WfLightControl,
    public std::enable_shared_from_this<WfLightControl>
{
  private:
    DDCA_Display_Ref ref;
    DDCA_Display_Info2 *info = nullptr;
    std::string connector;
    int max = 100;
    double brightness_wish = 0.0;
    bool wish_pending = false;

    int get_max()
    {
        return max;
    }

  public:
    WfLightDdcaControl(WayfireBacklight *parent, DDCA_Display_Ref _ref) : WfLightControl(parent)
    {
        ref = _ref;

        DDCA_Status status;

        // we want Info2 for the connector name
        status = ddca_get_display_info2(ref, &info);
        show_err("get display info", status);

        if (info == nullptr)
        {
            connector = "Unknown";
            max = 100;
            scale.set_target_value(0.0);
            name_button.set_label(get_name());
            return;
        }

        // drm_card_connector is something like cardX-<connector-name>
        connector = std::string(info->drm_card_connector);
        auto dash = connector.find("-");
        if (dash != std::string::npos)
        {
            connector = connector.substr(dash + 1, connector.size());
        }

        DDCA_Display_Handle handle;
        status = ddca_open_display2(info->dref, false, &handle);
        show_err("open display", status);

        DDCA_Non_Table_Vcp_Value value;
        status = ddca_get_non_table_vcp_value(handle, VCP_BRIGHTNESS_CODE, &value);
        if (status)
        {
            // the display may have vanished between listing and opening it
            show_err("get max brightness", status);
            max = 100;
        } else
        {
            max = value.mh << 8 | value.ml;
        }
        ddca_close_display(handle);

        // displays that only passed the direct brightness probe have no
        // capabilities cached, so the maximum read back can be meaningless
        if (max <= 0)
        {
            max = 100;
        }

        scale.set_target_value(get_brightness());
        update_parent_icon();
        name_button.set_label(get_name());
    }

    ~WfLightDdcaControl()
    {
        free(info);
    }

    std::string get_connector() override
    {
        return connector;
    }

    std::string get_name() override
    {
        // label the control with the DRM connector name (e.g. "DP-3"), the
        // same identity wdisplays shows; the EDID model name is only a
        // fallback for displays whose connector could not be resolved
        if (!connector.empty())
        {
            return connector;
        }

        if (info && std::string(info->model_name) != "")
        {
            return std::string(info->model_name);
        }

        return "Unknown";
    }

    void set_brightness(double brightness) override
    {
        brightness_wish = brightness;

        // set the value in another thread to not block panel, as it can take a while
        // even if we accidentally have another call go through, it's no biggie.
        // The thread keeps the control alive via shared_from_this(): if the
        // monitor is disconnected (control removed) mid-write, the object
        // stays valid until the write finishes instead of being freed under
        // the thread.
        if (!wish_pending)
        {
            wish_pending = true;
            auto self = std::static_pointer_cast<WfLightDdcaControl>(shared_from_this());
            std::thread([self] ()
            {
                self->writevcp();
            }).detach();
        }

        parent->cancel_popover_timeout();
        update_parent_icon();

        // we don't really have a good way to track changes to the monitor's brightness, so here,
        // we don't update on external changes and just update the controls of the other widgets
        // see watching for VCP changes : https://github.com/rockowitz/ddcutil/issues/589
        for (auto control : DdcaSurveillor::get().ref_to_controls[ref])
        {
            control->set_scale_target_value(brightness);
        }
    }

    void writevcp()
    {
        if (info == nullptr)
        {
            wish_pending = false;
            return;
        }

        double target = brightness_wish;

        DDCA_Display_Handle handle;
        DDCA_Status status = ddca_open_display2(info->dref, false, &handle);
        if (status)
        {
            show_err("open display", status);
            wish_pending = false;
            return;
        }

        uint16_t value = (uint16_t)(get_max() * target);
        uint8_t sh     = value >> 8;
        uint8_t sl     = value & 0xFF;
        status = ddca_set_non_table_vcp_value(handle, VCP_BRIGHTNESS_CODE, sh, sl);
        show_err("set brightness", status);
        ddca_close_display(handle);

        // value changed again, re-run
        // for this to be infinite recursion, the user needs to constantly keep
        // moving the slider before the write is done, should be safe enough
        if (brightness_wish != target)
        {
            writevcp();
        }

        wish_pending = false;
    }

    double get_brightness() override
    {
        if (info == nullptr)
        {
            return 0.0;
        }

        DDCA_Display_Handle handle;
        DDCA_Status status = ddca_open_display2(info->dref, false, &handle);
        if (status)
        {
            show_err("open display", status);
            return 0.0;
        }

        DDCA_Non_Table_Vcp_Value value;
        status = ddca_get_non_table_vcp_value(handle, VCP_BRIGHTNESS_CODE, &value);
        if (status)
        {
            show_err("get brightness", status);
            ddca_close_display(handle);
            return 0.0;
        }

        ddca_close_display(handle);
        return (value.sh << 8 | value.sl) / 100.0;
    }
};

DdcaSurveillor::DdcaSurveillor()
{
    DDCA_Status status;
    status = ddca_init2(NULL, DDCA_SYSLOG_ERROR, DDCA_INIT_OPTIONS_NONE, NULL);
    show_err("ddca init", status);

    ddca_enable_dynamic_sleep(true);

    // NOTE: we deliberately do NOT use ddca_register_display_status_callback()
    // / ddca_start_watch_displays() here. ddcutil's watcher threads probe the
    // i2c buses on their own and race with our main-thread API calls; they
    // have a tendency to segfault when a monitor is disconnected (the gtk4
    // version dropped them for exactly this reason). Instead we refresh the
    // whole display list from GDK's monitor-added/monitor-removed events,
    // which always run on the main thread.
    mon_list_conn = WayfireShellApp::get().signal_monitor_list_changed().connect(
        [this] ()
    {
        schedule_rescan();
    });

    ddca_enable_verify(false);
    for (auto ref : usable_display_refs())
    {
        ref_to_controls[ref];
    }
}

DdcaSurveillor::~DdcaSurveillor()
{
    if (mon_list_conn.connected())
    {
        mon_list_conn.disconnect();
    }
}

void DdcaSurveillor::schedule_rescan()
{
    // A hotplug emits a burst of monitor events (removed + added, sometimes
    // several); coalesce them into one (expensive) redetect, and defer it off
    // GDK's own signal iteration so we never touch ddcutil while GDK is still
    // tearing down the old monitor.
    if (rescan_pending)
    {
        return;
    }

    rescan_pending = true;
    Glib::signal_idle().connect_once([this] ()
    {
        rescan_pending = false;
        rescan_mccs_monitors();
    });
}

void DdcaSurveillor::rescan_mccs_monitors()
{
    ddca_redetect_displays();

    // ddcutil hands out fresh display refs on every redetect, so refs are
    // useless as long-term identities: tear everything down and rebuild from
    // the authoritative list. The widget-level connector dedup guarantees we
    // still end up with exactly one slider per physical monitor.
    for (auto& [ref, controls] : ref_to_controls)
    {
        for (auto& control : controls)
        {
            control->get_parent()->rem_control(control.get());
        }
    }

    ref_to_controls.clear();

    for (auto ref : usable_display_refs())
    {
        auto& controls = ref_to_controls[ref];

        for (auto widget : widgets)
        {
            auto control = std::make_shared<WfLightDdcaControl>(widget, ref);
            if (widget->add_control(control))
            {
                controls.push_back(control);
            }
        }
    }
}

void DdcaSurveillor::catch_up_widget(WayfireBacklight *widget)
{
    for (auto& [ref, controls] : ref_to_controls)
    {
        auto control = std::make_shared<WfLightDdcaControl>(widget, ref);
        if (widget->add_control(control))
        {
            controls.push_back(control);
        }
    }
}

void DdcaSurveillor::strip_widget(WayfireBacklight *widget)
{
    for (auto& [ref, controls] : ref_to_controls)
    {
        controls.erase(std::remove_if(controls.begin(), controls.end(),
            [widget] (const std::shared_ptr<WfLightControl>& c)
        {
            return c->get_parent() == widget;
        }),
            controls.end());
    }
}

DdcaSurveillor& DdcaSurveillor::get()
{
    if (!instance)
    {
        instance = std::unique_ptr<DdcaSurveillor>(new DdcaSurveillor());
    }

    return *instance;
}
