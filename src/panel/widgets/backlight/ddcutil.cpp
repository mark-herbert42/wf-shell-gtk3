#include <ddcutil_types.h>
#include <ddcutil_c_api.h>
#include <ddcutil_status_codes.h>

#include <iostream>
#include <thread>
#include <algorithm>

#include "backlight.hpp"

#define VCP_BRIGHTNESS_CODE 0x10

void show_err(std::string location, DDCA_Status status)
{
    if (status && (status != DDCRC_OK))
    {
        std::cerr << location << " :" << ddca_rc_name(status) << " : " << ddca_rc_desc(status)
                  << "\n";
    }
}

// Resolve the DRM connector (e.g. "DP-3") for a display ref. ddcutil can hand
// out a different DDCA_Display_Ref for the same physical monitor between the
// startup info-list and a connection event, so the connector (not the ref) is
// the stable identity we use to avoid registering the same monitor twice.
static std::string connector_for_ref(DDCA_Display_Ref ref)
{
    DDCA_Display_Info2 *info = nullptr;
    DDCA_Status status = ddca_get_display_info2(ref, &info);
    if (status || !info)
    {
        return "";
    }

    std::string conn = std::string(info->drm_card_connector);
    free(info);

    auto dash = conn.find("-");
    if (dash != std::string::npos)
    {
        conn = conn.substr(dash + 1);
    }

    return conn;
}

class WfLightDdcaControl : public WfLightControl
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
            label.set_text(get_name());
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

        scale.set_target_value(get_brightness());
        update_parent_icon();
        label.set_text(get_name());
    }

    std::string get_connector() override
    {
        return connector;
    }

    std::string get_name() override
    {
        // prefer the model name reported by the monitor, fall back to the
        // connector (e.g. "DP-4") so the control is always identifiable
        if (info && std::string(info->model_name) != "")
        {
            return std::string(info->model_name);
        }

        return connector;
    }

    void set_brightness(double brightness) override
    {
        brightness_wish = brightness;

        // set the value in another thread to not block panel, as it can take a while
        // even if we accidentally have another call go through, it's no biggie
        if (!wish_pending)
        {
            wish_pending = true;
            std::thread(writevcp, this).detach();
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

    static void writevcp(WfLightDdcaControl *control)
    {
        if (control->info == nullptr)
        {
            control->wish_pending = false;
            return;
        }

        double target = control->brightness_wish;

        DDCA_Display_Handle handle;
        DDCA_Status status = ddca_open_display2(control->info->dref, false, &handle);
        if (status)
        {
            show_err("open display", status);
            control->wish_pending = false;
            return;
        }

        uint16_t value = (uint16_t)(control->get_max() * target);
        uint8_t sh     = value >> 8;
        uint8_t sl     = value & 0xFF;
        status = ddca_set_non_table_vcp_value(handle, VCP_BRIGHTNESS_CODE, sh, sl);
        show_err("set brightness", status);
        ddca_close_display(handle);

        // value changed again, re-run
        // for this to be infinite recursion, the user needs to constantly keep
        // moving the slider before the write is done, should be safe enough
        if (control->brightness_wish != target)
        {
            writevcp(control);
        }

        control->wish_pending = false;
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

    // watch for new valid monitors
    // when ddcutil implements DDCA_EVENT_CLASS_DPMS, we can handle it
    status = ddca_register_display_status_callback(on_display_change);
    show_err("register callback", status);
    status = ddca_start_watch_displays(DDCA_EVENT_CLASS_DISPLAY_CONNECTION);
    show_err("start watch displays", status);

    ddca_enable_verify(false);
    DDCA_Display_Info_List *display_list = NULL;
    ddca_get_display_info_list2(false, &display_list);

    for (int i = 0; i < display_list->ct; i++)
    {
        ref_to_controls[display_list->info[i].dref];
    }
}

DdcaSurveillor::~DdcaSurveillor()
{
    ddca_stop_watch_displays(false);
}

void DdcaSurveillor::on_display_change(DDCA_Display_Status_Event event)
{
    // ddcutil calls this from its own watch thread. All widget bookkeeping
    // (add_control/rem_control) touches the GTK widget tree and MUST run on
    // the main thread, otherwise we race with the panel's own callbacks and
    // segfault (see the gtk4 version's note about ddcutil watcher threads).
    Glib::signal_idle().connect_once([event] ()
    {
        if (event.event_type == DDCA_EVENT_DISPLAY_CONNECTED)
        {
            // Displays present at startup are already handled by catch_up_widget.
            // ddcutil may report the same monitor under a different display ref
            // on a connection event, so match on the stable connector rather
            // than the ref to avoid registering (and listing) it twice.
            std::string conn = connector_for_ref(event.dref);
            if (!conn.empty())
            {
                for (auto& [ref, ctrls] : DdcaSurveillor::get().ref_to_controls)
                {
                    for (auto& c : ctrls)
                    {
                        if (c->get_connector() == conn)
                        {
                            return;
                        }
                    }
                }
            }

            auto& controls = DdcaSurveillor::get().ref_to_controls[event.dref];
            for (auto& widget : DdcaSurveillor::get().widgets)
            {
                auto control = std::make_shared<WfLightDdcaControl>(widget, event.dref);
                controls.push_back(control);
                widget->add_control(control);
            }
        } else if (event.event_type == DDCA_EVENT_DISPLAY_DISCONNECTED)
        {
            auto it = DdcaSurveillor::get().ref_to_controls.find(event.dref);
            if (it == DdcaSurveillor::get().ref_to_controls.end())
            {
                return;
            }

            for (auto& control : it->second)
            {
                control->get_parent()->rem_control(control.get());
            }

            DdcaSurveillor::get().ref_to_controls.erase(it);
        }
    });
}

void DdcaSurveillor::catch_up_widget(WayfireBacklight *widget)
{
    for (auto& [ref, controls] : ref_to_controls)
    {
        auto control = std::make_shared<WfLightDdcaControl>(widget, ref);
        controls.push_back(control);
        widget->add_control(control);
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
