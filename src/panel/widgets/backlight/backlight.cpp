#include <algorithm>
#include <limits>
#include <memory>
#include <iostream>

#include "backlight.hpp"
#include "wf-popover.hpp"
#include "wf-shell-app.hpp"
#include "gtk-utils.hpp"
#include "icon-select.hpp"

#define ICON(value) icon_from_range(brightness_display_icons, value)

WfLightControl::WfLightControl(WayfireBacklight *_parent)
{
    parent = _parent;

    scale.set_range(0.0, 1.0);
    slider_length.set_callback([=] ()
    {
        scale.set_size_request(slider_length.value());
    });
    scale.set_size_request(slider_length.value());

    scale.set_user_changed_callback([this] ()
    {
        this->set_brightness(scale.get_target_value());
    });

    set_orientation(Gtk::Orientation::ORIENTATION_VERTICAL);
    pack_start(label);
    pack_start(scale);
}

WayfireBacklight* WfLightControl::get_parent()
{
    return parent;
}

void WfLightControl::set_scale_target_value(double brightness)
{
    scale.set_target_value(brightness);
    update_parent_icon();
}

double WfLightControl::get_scale_target_value()
{
    return scale.get_target_value();
}

void WfLightControl::update_parent_icon()
{
    if (parent->ctrl_this_display.get() != this)
    {
        return;
    }

    parent->update_icon();

    if (!parent->popup_on_change)
    {
        return;
    }

    auto popover = parent->button->get_popover();

    // Open the popover only if it isn't already shown. This is a notification
    // of an external change (e.g. the "light" CLI), so it must not steal
    // keyboard focus - mirrors the volume widget's external-change path.
    if (!popover->is_visible())
    {
        parent->button->set_keyboard_interactive(false);
        popover->popup();
        parent->button->set_keyboard_interactive(true);
    }

    // Re-arm the auto-hide timer on *every* change, so a burst of brightness
    // steps keeps the popover open (and the bar animating) instead of closing
    // after the first one.
    parent->check_set_popover_timeout();
}

void LightManager::add_widget(WayfireBacklight *widget)
{
    widgets.push_back(widget);
    catch_up_widget(widget);
}

void LightManager::rem_widget(WayfireBacklight *widget)
{
    strip_widget(widget);
    widgets.erase(std::find(widgets.begin(), widgets.end(), widget));
}

WayfireBacklight::WayfireBacklight(WayfireOutput *output)
{
    this->output = output;
}

WayfireBacklight::~WayfireBacklight()
{
    SysfsSurveillor::get().rem_widget(this);
#ifdef HAVE_DDCUTIL
    DdcaSurveillor::get().rem_widget(this);
#endif
}

void WayfireBacklight::init(Gtk::HBox *container)
{
    button = std::make_unique<WayfireMenuButton>("panel");
    button->add(icon);
    button->show();
    popover = button->get_popover();

    // layout
    box.set_orientation(Gtk::Orientation::ORIENTATION_VERTICAL);

    auto set_spacing = [=] ()
    {
        box.set_spacing(spacing);
        display_box.set_spacing(spacing);
        other_box.set_spacing(spacing);
    };
    set_spacing();
    spacing.set_callback(set_spacing);

    disp_othr_sep.set_orientation(Gtk::Orientation::ORIENTATION_HORIZONTAL);

    display_label.set_text("This monitor");
    display_box.pack_start(display_label);
    display_box.set_orientation(Gtk::Orientation::ORIENTATION_VERTICAL);

    other_label.set_text("Other monitors");
    other_box.pack_start(other_label);
    other_box.set_orientation(Gtk::Orientation::ORIENTATION_VERTICAL);

    // the three sections live in the popover box; empty ones are hidden by
    // hide_unused() once we know which controls we actually have
    box.pack_start(display_box);
    box.pack_start(disp_othr_sep);
    box.pack_start(other_box);

    popover->add(box);
    popover->get_style_context()->add_class("backlight-popover");

    container->pack_start(*button);

    SysfsSurveillor::get().add_widget(this);
#ifdef HAVE_DDCUTIL
    DdcaSurveillor::get().add_widget(this);
#endif

    // gtk only draws a widget once it and all of its ancestors have been
    // shown; realize the whole popover subtree, then hide the empty sections.
    box.show_all();
    hide_unused();
    update_icon();
}

void WayfireBacklight::hide_unused()
{
    // hide the sections (and the separator) that have no controls in them
    bool disp_show = ctrl_this_display != nullptr;
    // other_box always contains at least its label
    bool othr_show = other_box.get_children().size() > 1;

    display_box.set_visible(disp_show);
    other_box.set_visible(othr_show);
    disp_othr_sep.set_visible(disp_show && othr_show);
}

void WayfireBacklight::add_control(std::shared_ptr<WfLightControl> control)
{
    // the first control we find is treated as the display this panel is on;
    // every other control goes into the "other monitors" section. Both
    // sections are always present in the box and shown/hidden by hide_unused().
    if (!ctrl_this_display)
    {
        ctrl_this_display = control;
        display_box.pack_start(*control);
        update_icon();
    } else
    {
        other_box.pack_start(*control);
    }

    // controls can be added after init (a device appearing at runtime), so
    // make sure the freshly added subtree is actually shown
    control->show_all();

    hide_unused();
    controls.push_back(control);
}

void WayfireBacklight::rem_control(WfLightControl *control)
{
    if (control == ctrl_this_display.get())
    {
        display_box.remove(*control);
        ctrl_this_display = nullptr;
        update_icon();
    } else
    {
        other_box.remove(*control);
    }

    hide_unused();

    controls.erase(std::remove_if(controls.begin(), controls.end(),
        [control] (const std::shared_ptr<WfLightControl>& c)
    {
        return c.get() == control;
    }),
        controls.end());
}

void WayfireBacklight::update_icon()
{
    int size = (int)icon_size > 0 ? (int)icon_size : 28;

    // if there is no control for this display, ICON(-1) selects the
    // "unavailable" icon (see brightness_display_icons)
    double value = ctrl_this_display ?
        ctrl_this_display->get_scale_target_value() : -1.0;

    set_image_icon(icon, ICON(value), size);
}

bool WayfireBacklight::on_popover_timeout(int timer)
{
    popover_timeout.disconnect();
    popover->popdown();
    return false;
}

void WayfireBacklight::check_set_popover_timeout()
{
    popover_timeout.disconnect();

    // don't auto-hide while the user is interacting with the popover
    if (button->is_popover_focused())
    {
        return;
    }

    popover_timeout = Glib::signal_timeout().connect(sigc::bind(sigc::mem_fun(*this,
        &WayfireBacklight::on_popover_timeout), 0), popup_timeout * 1000);
}

void WayfireBacklight::cancel_popover_timeout()
{
    popover_timeout.disconnect();
}
