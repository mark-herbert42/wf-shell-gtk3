#include <algorithm>
#include <limits>
#include <memory>
#include <iostream>

#include <gdk/gdk.h>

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
    name_button.get_style_context()->add_class("light-name-button");
    /* GTK only delivers event types listed in the widget's event mask; the
     * scroll mask is not enabled by default (the volume widget does the same). */
    name_button.set_events(name_button.get_events() | Gdk::SCROLL_MASK | Gdk::SMOOTH_SCROLL_MASK);
    name_button.signal_scroll_event().connect(
        sigc::mem_fun(*this, &WfLightControl::on_name_scroll));
    pack_start(name_button);
    pack_start(scale);
}

/* Mouse wheel over the monitor-name button changes that monitor's brightness.
 * GTK delivers scroll events to the widget under the pointer, so this only
 * fires while the cursor hovers over this control's button. */
bool WfLightControl::on_name_scroll(GdkEventScroll *event)
{
    if (!parent)
    {
        return false;
    }

    double delta = event->delta_y;
    if (delta == 0)
    {
        /* Some devices report discrete steps without deltas. */
        if (event->direction == GDK_SCROLL_UP)
        {
            delta = -1;
        } else if (event->direction == GDK_SCROLL_DOWN)
        {
            delta = 1;
        }
    }

    /* The scale is normalized to 0..1; a single wheel notch moves it by
     * sensitivity/100 (1% per notch with the default sensitivity of 1). */
    delta *= parent->scroll_sensitivity / 100.0;
    if (parent->invert_scroll)
    {
        delta = -delta;
    }

    double current = get_scale_target_value();
    double target  = std::clamp(current - delta, 0.0, 1.0);
    if (target == current)
    {
        return false;
    }

    set_scale_target_value(target);

    /* set_scale_target_value() only moves the bar; the device is written on
     * drags via the scale's user-changed callback, so the scroll path must
     * push the new value to the monitor itself. */
    set_brightness(target);

    /* Keep the popover open (and its auto-hide timer re-armed) while the
     * user is scrolling, even for controls that are not the panel's own
     * display (update_parent_icon ignores those). */
    parent->check_set_popover_timeout();
    return true;
}

WayfireBacklight* WfLightControl::get_parent()
{
    return parent;
}

void WfLightControl::invalidate()
{
    parent = nullptr;
}

void WfLightControl::set_scale_target_value(double brightness, bool popup)
{
    scale.set_target_value(brightness);

    if (!parent)
    {
        return;
    }

    if (popup)
    {
        update_parent_icon();
    } else if (parent->ctrl_this_display.get() == this)
    {
        // keep the panel icon in sync, but don't pop the popover (used for
        // changes we ourselves just wrote, so we don't fight the user's drag
        // or pop the popover on the other panel)
        parent->update_icon();
    }
}

double WfLightControl::get_scale_target_value()
{
    return scale.get_target_value();
}

void WfLightControl::update_parent_icon()
{
    if (!parent || (parent->ctrl_this_display.get() != this))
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

    popover_timeout.disconnect();

    // surveillor callbacks queued on the main thread may still hold shared
    // pointers to our controls after this widget is destroyed (monitor
    // hotplug while an inotify/ddcutil event is in flight); detach them so
    // they cannot reach back into this freed widget.
    for (auto& control : controls)
    {
        control->invalidate();
    }
}

void WayfireBacklight::init(Gtk::HBox *container)
{
    button = std::make_unique<WayfireMenuButton>("panel");
    button->add(icon);
    button->show();
    popover = button->get_popover();

    // layout: a single flat list of every detected monitor, each labelled with
    // its connector. gtk3 can't tell which control is the panel's own display,
    // so we no longer group them into "this"/"other".
    box.set_orientation(Gtk::Orientation::ORIENTATION_VERTICAL);

    auto set_spacing = [=] ()
    {
        box.set_spacing(spacing);
    };
    set_spacing();
    spacing.set_callback(set_spacing);

    popover->add(box);
    popover->get_style_context()->add_class("backlight-popover");


    container->pack_start(*button);

    SysfsSurveillor::get().add_widget(this);
#ifdef HAVE_DDCUTIL
    DdcaSurveillor::get().add_widget(this);
#endif

    // gtk only draws a widget once it and all of its ancestors have been shown
    box.show_all();
    update_icon();
}

bool WayfireBacklight::add_control(std::shared_ptr<WfLightControl> control)
{
    // The DRM connector is the stable identity of a monitor: ddcutil can
    // report the same physical display under different display refs (startup
    // info-list vs. connection events, sleep/wake, redetect), and a monitor
    // can even be exposed by both the sysfs and ddcutil surveillors. Never
    // list the same connector twice, otherwise the user gets duplicated
    // sliders (e.g. two "Type-C" bars for one monitor).
    const std::string connector = control->get_connector();
    if (!connector.empty())
    {
        for (auto& existing : controls)
        {
            if (existing->get_connector() == connector)
            {
                return false;
            }
        }
    }

    // every control goes straight into the list. The first one we find is kept
    // as the "primary" control used for the panel icon and mouse-wheel scroll.
    if (!ctrl_this_display)
    {
        ctrl_this_display = control;
    }

    box.pack_start(*control);

    // controls can be added after init (a device appearing at runtime)
    control->show_all();

    update_icon();
    controls.push_back(control);
    return true;
}

void WayfireBacklight::rem_control(WfLightControl *control)
{
    box.remove(*control);

    controls.erase(std::remove_if(controls.begin(), controls.end(),
        [control] (const std::shared_ptr<WfLightControl>& c)
    {
        return c.get() == control;
    }),
        controls.end());

    // if the primary control went away, fall back to any remaining one so the
    // panel icon keeps reflecting a real display
    if (control == ctrl_this_display.get())
    {
        ctrl_this_display = controls.empty() ? nullptr : controls.front();
    }

    update_icon();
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
