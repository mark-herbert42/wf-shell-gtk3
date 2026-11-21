#include <gtkmm/menu.h>
#include <gtkmm/image.h>
#include <gtkmm/label.h>
#include <gtkmm/button.h>
#include <gtkmm/icontheme.h>
#include <gtkmm/gesturedrag.h>
#include <giomm/desktopappinfo.h>
#include <iostream>
#include <functional>
#include <set>
#include <algorithm>

#include <gdkmm/seat.h>
#include <gdk/gdkwayland.h>
#include <cmath>

#include <glibmm.h>
#include "toplevel.hpp"
#include "gtk-utils.hpp"
#include "panel.hpp"
#include <cassert>

namespace
{
extern zwlr_foreign_toplevel_handle_v1_listener toplevel_handle_v1_impl;
extern xfce_foreign_toplevel_handle_v1_listener xfce_handle_v1_impl;
}

namespace IconProvider
{
void set_image_from_icon(Gtk::Image& image,
    std::string app_id_list, int size, int scale);
}

class WayfireToplevel::impl
{
    zwlr_foreign_toplevel_handle_v1 *handle, *parent;
    std::vector<zwlr_foreign_toplevel_handle_v1*> children;
    uint32_t state;

    /* xfce bridge: which workspace this toplevel is currently on */
    xfce_foreign_toplevel_handle_v1 *xfce_handle = nullptr;
    ext_workspace_handle_v1 *current_ws = nullptr;
    bool output_present = false;

    Gtk::Button button;
    Gtk::HBox button_contents;
    Gtk::Image image;
    Gtk::Label label;
    Gtk::Menu menu;
    Gtk::MenuItem minimize, maximize, close;
    Glib::RefPtr<Gtk::GestureDrag> drag_gesture;
    sigc::connection m_drag_timeout;

    Glib::ustring app_id, title;

    WfOption<bool> middle_click_close{"panel/middle_click_close"};
    WfOption<int> max_chars{"panel/window_list_max_chars"};

  public:
    WayfireWindowList *window_list;

    impl(WayfireWindowList *window_list, zwlr_foreign_toplevel_handle_v1 *handle)
    {
        this->window_list = window_list;
        this->handle = handle;
        this->parent = nullptr;

        /* The handle proxy may be shared by several window-lists (one per
         * output), and it is never destroyed (see ~WayfireToplevel::impl),
         * so the listener is registered once per proxy and dispatches
         * statically through live_window_lists. */
        static std::set<zwlr_foreign_toplevel_handle_v1*> listened_handles;
        if (listened_handles.insert(handle).second)
        {
            zwlr_foreign_toplevel_handle_v1_add_listener(handle,
                &toplevel_handle_v1_impl, nullptr);
        }

        /* The xfce bridge is created by WayfireToplevel's constructor, not
         * here, because it may need to be deferred (see init_xfce_bridge). */

        button.get_style_context()->add_class("window-button");
        button_contents.add(image);
        label.set_ellipsize(Pango::ELLIPSIZE_END);
        button_contents.add(label);
        button_contents.set_halign(Gtk::ALIGN_START);
        button.add(button_contents);
        button.set_tooltip_text("none");

        button.signal_clicked().connect_notify(
            sigc::mem_fun(this, &WayfireToplevel::impl::on_clicked));
        button.signal_size_allocate().connect_notify(
            sigc::mem_fun(this, &WayfireToplevel::impl::on_allocation_changed));
        button.property_scale_factor().signal_changed()
            .connect(sigc::mem_fun(this, &WayfireToplevel::impl::on_scale_update));
        button.signal_button_press_event().connect(
            sigc::mem_fun(this, &WayfireToplevel::impl::on_button_press_event));

        minimize.set_label("Minimize");
        maximize.set_label("Maximize");
        close.set_label("Close");
        minimize.signal_activate().connect(
            sigc::mem_fun(this, &WayfireToplevel::impl::on_menu_minimize));
        maximize.signal_activate().connect(
            sigc::mem_fun(this, &WayfireToplevel::impl::on_menu_maximize));
        close.signal_activate().connect(
            sigc::mem_fun(this, &WayfireToplevel::impl::on_menu_close));
        menu.attach(minimize, 0, 1, 0, 1);
        menu.attach(maximize, 0, 1, 1, 2);
        menu.attach(close, 0, 1, 2, 3);
        menu.attach_to_widget(button);
        menu.show_all();

        button.drag_dest_set(Gtk::DEST_DEFAULT_MOTION & Gtk::DEST_DEFAULT_HIGHLIGHT, Gdk::DragAction(0));

        button.signal_drag_motion().connect(
            [this] (const Glib::RefPtr<Gdk::DragContext>, gint x, gint y, guint time) -> bool
        {
            if (!m_drag_timeout)
            {
                m_drag_timeout = Glib::signal_timeout().connect(sigc::mem_fun(this,
                    &WayfireToplevel::impl::drag_paused), 700);
            }

            return true;
        });

        button.signal_drag_leave().connect(
            [this] (const Glib::RefPtr<Gdk::DragContext>, guint time)
        {
            if (m_drag_timeout)
            {
                m_drag_timeout.disconnect();
            }
        });

        drag_gesture = Gtk::GestureDrag::create(button);
        drag_gesture->signal_drag_begin().connect_notify(
            sigc::mem_fun(this, &WayfireToplevel::impl::on_drag_begin));
        drag_gesture->signal_drag_update().connect_notify(
            sigc::mem_fun(this, &WayfireToplevel::impl::on_drag_update));
        drag_gesture->signal_drag_end().connect_notify(
            sigc::mem_fun(this, &WayfireToplevel::impl::on_drag_end));

        this->window_list = window_list;

        max_chars.set_callback([this] ()
        {
            set_max_width(max_width);
        });
    }

    int grab_off_x;
    double grab_start_x, grab_start_y;
    double grab_abs_start_x;
    bool drag_exceeds_threshold;

    bool drag_paused()
    {
        auto gseat = Gdk::Display::get_default()->get_default_seat();
        auto seat  = gdk_wayland_seat_get_wl_seat(gseat->gobj());
        zwlr_foreign_toplevel_handle_v1_activate(handle, seat);
        return false;
    }

    void on_drag_begin(double _x, double _y)
    {
        auto& container = window_list->box;
        /* Set grab start, before transforming it to absolute position */
        grab_start_x = _x;
        grab_start_y = _y;

        set_classes(state);
        window_list->box.set_top_widget(&button);

        /* Find the distance between pointer X and button origin */
        int x = container.get_absolute_position(_x, button);
        grab_abs_start_x = x;

        /* Find button corner in window-relative coords */
        int loc_x = container.get_absolute_position(0, button);
        grab_off_x = x - loc_x;

        drag_exceeds_threshold = false;
    }

    static constexpr int DRAG_THRESHOLD = 3;
    void on_drag_update(double _x, double)
    {
        auto& container = window_list->box;
        /* Window was not just clicked, but also dragged. Ignore the next click,
         * which is the one that happens when the drag gesture ends. */
        set_ignore_next_click();

        int x = _x + grab_start_x;
        x = container.get_absolute_position(x, button);
        if (std::abs(x - grab_abs_start_x) > DRAG_THRESHOLD)
        {
            drag_exceeds_threshold = true;
        }

        auto hovered_button = container.get_widget_at(x);

        if ((hovered_button != &button) && hovered_button)
        {
            auto children = container.get_unsorted_widgets();
            auto it = std::find(children.begin(), children.end(), hovered_button);
            container.reorder_child(button, it - children.begin());
        }

        /* Make sure the grabbed button always stays at the same relative position
         * to the DnD position */
        int target_x = x - grab_off_x;
        window_list->box.set_top_x(target_x);
    }

    void on_drag_end(double _x, double _y)
    {
        int x     = _x + grab_start_x;
        int y     = _y + grab_start_y;
        int width = button.get_allocated_width();
        int height = button.get_allocated_height();

        window_list->box.set_top_widget(nullptr);
        set_classes(state);

        /* When a button is dropped after dnd, we ignore the unclick
         * event so action doesn't happen in addition to dropping.
         * If the drag ends and the unclick event happens outside
         * the button, unset ignore_next_click or else the next
         * click on the button won't cause action. */
        if ((x < 0) || (x > width) || (y < 0) || (y > height))
        {
            unset_ignore_next_click();
        }

        /* When dragging with touch or pen, we allow some small movement while
         * still counting the action as button press as opposed to only dragging. */
        if (!drag_exceeds_threshold)
        {
            unset_ignore_next_click();
        }
    }

    bool on_button_press_event(GdkEventButton *event)
    {
        if (event->type == GDK_BUTTON_PRESS)
        {
            if (event->button == 3)
            {
                menu.popup_at_widget(&button, Gdk::GRAVITY_NORTH, Gdk::GRAVITY_SOUTH, NULL);
                return true; // It has been handled.
            } else if ((event->button == 2) && middle_click_close)
            {
                zwlr_foreign_toplevel_handle_v1_close(handle);
                return true;
            }
        }

        return false;
    }

    void on_menu_minimize()
    {
        menu.popdown();
        if (state & WF_TOPLEVEL_STATE_MINIMIZED)
        {
            zwlr_foreign_toplevel_handle_v1_unset_minimized(handle);
        } else
        {
            zwlr_foreign_toplevel_handle_v1_set_minimized(handle);
        }
    }

    void on_menu_maximize()
    {
        menu.popdown();
        if (state & WF_TOPLEVEL_STATE_MAXIMIZED)
        {
            zwlr_foreign_toplevel_handle_v1_unset_maximized(handle);
        } else
        {
            zwlr_foreign_toplevel_handle_v1_set_maximized(handle);
        }
    }

    void on_menu_close()
    {
        menu.popdown();
        zwlr_foreign_toplevel_handle_v1_close(handle);
    }

    bool ignore_next_click = false;
    void set_ignore_next_click()
    {
        ignore_next_click = true;

        /* Make sure that the view doesn't show clicked on animations while
         * dragging (this happens only on some themes) */
        button.set_state_flags(Gtk::STATE_FLAG_SELECTED |
            Gtk::STATE_FLAG_DROP_ACTIVE | Gtk::STATE_FLAG_PRELIGHT);
    }

    void unset_ignore_next_click()
    {
        ignore_next_click = false;
        button.unset_state_flags(Gtk::STATE_FLAG_SELECTED |
            Gtk::STATE_FLAG_DROP_ACTIVE | Gtk::STATE_FLAG_PRELIGHT);
    }

    void on_clicked()
    {
        /* If the button was dragged, we don't want to register the click.
         * Subsequent clicks should be handled though. */
        if (ignore_next_click)
        {
            unset_ignore_next_click();
            return;
        }

        bool child_activated = false;
        for (auto c : get_children())
        {
            if (window_list->toplevels[c]->get_state() & WF_TOPLEVEL_STATE_ACTIVATED)
            {
                child_activated = true;
                break;
            }
        }

        if (!(state & WF_TOPLEVEL_STATE_ACTIVATED) && !child_activated)
        {
            auto gseat = Gdk::Display::get_default()->get_default_seat();
            auto seat  = gdk_wayland_seat_get_wl_seat(gseat->gobj());
            zwlr_foreign_toplevel_handle_v1_activate(handle, seat);
        } else
        {
            send_rectangle_hint();
            if (state & WF_TOPLEVEL_STATE_MINIMIZED)
            {
                zwlr_foreign_toplevel_handle_v1_unset_minimized(handle);
            } else
            {
                zwlr_foreign_toplevel_handle_v1_set_minimized(handle);
            }
        }
    }

    void on_allocation_changed(Gtk::Allocation& alloc)
    {
        send_rectangle_hint();
        window_list->scrolled_window.queue_allocate();
    }

    void on_scale_update()
    {
        set_app_id(app_id);
    }

    void set_app_id(std::string app_id)
    {
        WfOption<int> minimal_panel_height{"panel/minimal_height"};
        this->app_id = app_id;
        IconProvider::set_image_from_icon(image, app_id,
            std::min(int(minimal_panel_height), 24), button.get_scale_factor());
    }

    void send_rectangle_hint()
    {
        Gtk::Widget *widget = &this->button;
        auto panel = WayfirePanelApp::get().panel_for_wl_output(window_list->output->wo);
        if (panel)
        {
            int x, y;
            widget->translate_coordinates(panel->get_window(), 0, 0, x, y);

            int width  = button.get_allocated_width();
            int height = button.get_allocated_height();
            zwlr_foreign_toplevel_handle_v1_set_rectangle(handle,
                panel->get_wl_surface(), x, y, width, height);
        }
    }

    int32_t max_width = 0;
    void set_title(std::string title)
    {
        this->title = title;
        button.set_tooltip_text(title);

        set_max_width(max_width);
    }

    Glib::ustring shorten_title(int show_chars)
    {
        if (show_chars == 0)
        {
            return "";
        }

        int title_len = title.length();
        Glib::ustring short_title = title.substr(0, show_chars);
        if (title_len - show_chars >= 2)
        {
            short_title += "..";
        } else if (title_len != show_chars)
        {
            short_title += ".";
        }

        return short_title;
    }

    int get_button_preferred_width()
    {
        int min_width, preferred_width;
        button.get_preferred_width(min_width, preferred_width);

        return preferred_width;
    }

    /* Number of title characters we are willing to show, limited by both
     * the max_chars option (if set) and the current title length. */
    int limit_chars(int title_len)
    {
        int limit = max_chars;
        if ((limit > 0) && (limit < title_len))
        {
            return limit;
        }

        return title_len;
    }

    void set_max_width(int width)
    {
        this->max_width = width;
        if (max_width == 0)
        {
            this->button.set_size_request(-1, -1);
            this->label.set_text(shorten_title(limit_chars(title.length())));
            return;
        }

        this->button.set_size_request(width, -1);

        int show_chars = 0;
        for (show_chars = limit_chars(title.length()); show_chars > 0; show_chars--)
        {
            this->label.set_text(shorten_title(show_chars));
            if (get_button_preferred_width() <= max_width)
            {
                break;
            }
        }

        label.set_text(shorten_title(show_chars));
    }

    uint32_t get_state()
    {
        return this->state;
    }

    zwlr_foreign_toplevel_handle_v1 *get_parent()
    {
        return this->parent;
    }

    void set_parent(zwlr_foreign_toplevel_handle_v1 *parent)
    {
        this->parent = parent;
    }

    std::vector<zwlr_foreign_toplevel_handle_v1*>& get_children()
    {
        return this->children;
    }

    void remove_button()
    {
        auto& container = window_list->box;
        container.remove(button);
    }

    ext_workspace_handle_v1* get_workspace()
    {
        return current_ws;
    }

    void set_workspace(ext_workspace_handle_v1 *ws)
    {
        current_ws = ws;
        window_list->refresh_visibility();
    }

    /**
     * Create the xfce bridge handle. Deferred to after the initial registry
     * roundtrip (see WayfireToplevel::init_xfce_bridge) so that the
     * compositor can already report the window's current workspace.
     */
    void init_xfce_bridge()
    {
        if (xfce_handle || !window_list || !window_list->xfce_manager)
        {
            return;
        }

        xfce_handle =
            xfce_foreign_toplevel_manager_private_v1_get_xfce_foreign_toplevel_handle(
            window_list->xfce_manager, handle);
        xfce_foreign_toplevel_handle_v1_add_listener(xfce_handle,
            &xfce_handle_v1_impl, this);
    }

    /**
     * Add or remove the button according to the current visibility rules:
     * the toplevel must be on our output, must not have a parent (children are
     * hidden) and, if the option is enabled, must be on the active workspace.
     */
    void update_visibility()
    {
        auto& container = window_list->box;
        /* The compositor does not replay output_enter events for existing
         * windows when a window-list re-binds the toplevel manager (e.g.
         * after a monitor switch), so for those windows output_present can
         * never become true. The xfce bridge does report the workspace of
         * every window, and workspaces belong to exactly one output, which
         * gives us the same information. */
        bool on_output = output_present ||
            window_list->is_ws_on_my_output(current_ws);
        bool show = on_output && !parent &&
            window_list->on_current_workspace(current_ws);
        bool present = (button.get_parent() != nullptr);

        if (show && !present)
        {
            container.pack_start(button, false, false);
            container.show_all();
        } else if (!show && present)
        {
            container.remove(button);
        }

        update_menu_item_text();
    }

    void update_menu_item_text()
    {
        if (state & WF_TOPLEVEL_STATE_MINIMIZED)
        {
            minimize.set_label("Unminimize");
        } else
        {
            minimize.set_label("Minimize");
        }

        if (state & WF_TOPLEVEL_STATE_MAXIMIZED)
        {
            maximize.set_label("Unmaximize");
        } else
        {
            maximize.set_label("Maximize");
        }
    }

    void set_classes(uint32_t state)
    {
        if (state & WF_TOPLEVEL_STATE_ACTIVATED)
        {
            button.get_style_context()->add_class("activated");
            button.get_style_context()->remove_class("flat");
        } else
        {
            button.get_style_context()->add_class("flat");
            button.get_style_context()->remove_class("activated");
        }

        if (state & WF_TOPLEVEL_STATE_MINIMIZED)
        {
            button.get_style_context()->add_class("minimized");
        } else
        {
            button.get_style_context()->remove_class("minimized");
        }

        if (state & WF_TOPLEVEL_STATE_MAXIMIZED)
        {
            button.get_style_context()->add_class("maximized");
        } else
        {
            button.get_style_context()->remove_class("maximized");
        }
    }

    void set_state(uint32_t state)
    {
        this->state = state;
        set_classes(state);
        update_menu_item_text();
    }

    ~impl()
    {
        if (m_drag_timeout)
        {
            m_drag_timeout.disconnect();
        }

        /* The xfce handle proxy is created (and owned) by this toplevel
         * alone, so it is safe to destroy. The zwlr toplevel handle proxy
         * however is shared with every other live window-list and must NOT
         * be destroyed: a destroy would kill the other window-lists' view
         * of the same window and make the compositor close our connection.
         * Its listener is routed statically via live_window_lists, so it is
         * harmless to keep the proxy alive until process exit. */
        if (xfce_handle)
        {
            xfce_foreign_toplevel_handle_v1_destroy(xfce_handle);
            xfce_handle = nullptr;
        }
    }

    void handle_output_enter(wl_output *output)
    {
        if (window_list->output->wo == output)
        {
            output_present = true;
        }

        update_visibility();
    }

    void handle_output_leave(wl_output *output)
    {
        if (window_list->output->wo == output)
        {
            output_present = false;
        }

        update_visibility();
    }
};


WayfireToplevel::WayfireToplevel(WayfireWindowList *window_list,
    zwlr_foreign_toplevel_handle_v1 *handle, bool defer_xfce_bridge) :
    pimpl(new WayfireToplevel::impl(window_list, handle))
{
    if (defer_xfce_bridge)
    {
        /* The xfce bridge handle is created later, once the initial
         * registry roundtrip has delivered the ext-workspace resources
         * (see WayfireWindowList::init). */
        return;
    }

    pimpl->init_xfce_bridge();
}

void WayfireToplevel::init_xfce_bridge()
{
    pimpl->init_xfce_bridge();
}

void WayfireToplevel::set_width(int pixels)
{
    return pimpl->set_max_width(pixels);
}

std::vector<zwlr_foreign_toplevel_handle_v1*>& WayfireToplevel::get_children()
{
    return pimpl->get_children();
}

zwlr_foreign_toplevel_handle_v1*WayfireToplevel::get_parent()
{
    return pimpl->get_parent();
}

void WayfireToplevel::set_parent(zwlr_foreign_toplevel_handle_v1 *parent)
{
    return pimpl->set_parent(parent);
}

uint32_t WayfireToplevel::get_state()
{
    return pimpl->get_state();
}

void WayfireToplevel::update_visibility()
{
    pimpl->update_visibility();
}

void WayfireToplevel::set_workspace(ext_workspace_handle_v1 *ws)
{
    pimpl->set_workspace(ws);
}

ext_workspace_handle_v1*WayfireToplevel::get_workspace()
{
    return pimpl->get_workspace();
}

void WayfireToplevel::set_title(std::string title)
{
    pimpl->set_title(title);
}

void WayfireToplevel::set_app_id(std::string app_id)
{
    pimpl->set_app_id(app_id);
}

void WayfireToplevel::set_state(uint32_t state)
{
    pimpl->set_state(state);
}

void WayfireToplevel::handle_output_enter(wl_output *output)
{
    pimpl->handle_output_enter(output);
}

void WayfireToplevel::handle_output_leave(wl_output *output)
{
    pimpl->handle_output_leave(output);
}

WayfireWindowList*WayfireToplevel::get_window_list()
{
    return pimpl->window_list;
}

WayfireToplevel::~WayfireToplevel() = default;

using toplevel_t = zwlr_foreign_toplevel_handle_v1*;

/* The toplevel handle proxies are shared by all live window-lists and are
 * never destroyed, so their listeners must not reference any instance
 * directly. Events are routed by handle through the maps of the live
 * window-lists instead. */
static void for_each_toplevel(toplevel_t handle,
    std::function<void (WayfireWindowList*, WayfireToplevel*)> func)
{
    for (auto *window_list : live_window_lists)
    {
        auto it = window_list->toplevels.find(handle);
        if (it != window_list->toplevels.end())
        {
            func(window_list, it->second.get());
        }
    }
}

static void handle_toplevel_title(void*, toplevel_t handle, const char *title)
{
    for_each_toplevel(handle, [title] (WayfireWindowList*, WayfireToplevel *toplevel)
    {
        toplevel->set_title(title);
    });
}

static void handle_toplevel_app_id(void*, toplevel_t handle, const char *app_id)
{
    for_each_toplevel(handle, [app_id] (WayfireWindowList*, WayfireToplevel *toplevel)
    {
        toplevel->set_app_id(app_id);
    });
}

static void handle_toplevel_output_enter(void*, toplevel_t handle, wl_output *output)
{
    for_each_toplevel(handle, [output] (WayfireWindowList*, WayfireToplevel *toplevel)
    {
        toplevel->handle_output_enter(output);
    });
}

static void handle_toplevel_output_leave(void*, toplevel_t handle, wl_output *output)
{
    for_each_toplevel(handle, [output] (WayfireWindowList*, WayfireToplevel *toplevel)
    {
        toplevel->handle_output_leave(output);
    });
}

/* wl_array_for_each isn't supported in C++, so we have to manually
 * get the data from wl_array, see:
 *
 * https://gitlab.freedesktop.org/wayland/wayland/issues/34 */
template<class T>
static void array_for_each(wl_array *array, std::function<void(T)> func)
{
    assert(array->size % sizeof(T) == 0); // do not use malformed arrays
    for (T *entry = (T*)array->data; (char*)entry < ((char*)array->data + array->size); entry++)
    {
        func(*entry);
    }
}

static void handle_toplevel_state(void*, toplevel_t handle, wl_array *state)
{
    uint32_t flags = 0;
    array_for_each<uint32_t>(state, [&flags] (uint32_t st)
    {
        if (st == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED)
        {
            flags |= WF_TOPLEVEL_STATE_ACTIVATED;
        }

        if (st == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED)
        {
            flags |= WF_TOPLEVEL_STATE_MAXIMIZED;
        }

        if (st == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED)
        {
            flags |= WF_TOPLEVEL_STATE_MINIMIZED;
        }
    });

    for_each_toplevel(handle, [flags] (WayfireWindowList*, WayfireToplevel *toplevel)
    {
        toplevel->set_state(flags);
    });
}

static void handle_toplevel_done(void*, toplevel_t)
{
// auto impl = static_cast<WayfireToplevel::impl*> (data);
}

static void handle_toplevel_closed(void*, toplevel_t handle)
{
    for (auto *window_list : live_window_lists)
    {
        auto it = window_list->toplevels.find(handle);
        if (it == window_list->toplevels.end())
        {
            continue;
        }

        auto parent = it->second->get_parent();
        if (parent)
        {
            auto pit = window_list->toplevels.find(parent);
            if ((pit != window_list->toplevels.end()) && pit->second)
            {
                auto& children = pit->second->get_children();
                children.erase(std::find(children.begin(), children.end(), handle));
            }
        }

        window_list->handle_toplevel_closed(handle);
    }
}

static void handle_toplevel_parent(void*, toplevel_t handle, toplevel_t parent)
{
    for (auto *window_list : live_window_lists)
    {
        auto it = window_list->toplevels.find(handle);
        if (it == window_list->toplevels.end())
        {
            continue;
        }

        if (!parent)
        {
            auto old_parent = it->second->get_parent();
            if (old_parent)
            {
                auto pit = window_list->toplevels.find(old_parent);
                if ((pit != window_list->toplevels.end()) && pit->second)
                {
                    auto& children = pit->second->get_children();
                    children.erase(std::find(children.begin(), children.end(), handle));
                }
            }

            it->second->set_parent(nullptr);
            it->second->update_visibility();
            continue;
        }

        auto pit = window_list->toplevels.find(parent);
        if ((pit != window_list->toplevels.end()) && pit->second)
        {
            auto& children = pit->second->get_children();
            if (std::find(children.begin(), children.end(), handle) == children.end())
            {
                children.push_back(handle);
            }
        }

        it->second->set_parent(parent);
        it->second->update_visibility();
    }
}

namespace
{
struct zwlr_foreign_toplevel_handle_v1_listener toplevel_handle_v1_impl = {
    .title  = handle_toplevel_title,
    .app_id = handle_toplevel_app_id,
    .output_enter = handle_toplevel_output_enter,
    .output_leave = handle_toplevel_output_leave,
    .state  = handle_toplevel_state,
    .done   = handle_toplevel_done,
    .closed = handle_toplevel_closed,
    .parent = handle_toplevel_parent
};
}

static void handle_xfce_workspace_enter(void *data,
    xfce_foreign_toplevel_handle_v1*, ext_workspace_handle_v1 *ws)
{
    auto impl = static_cast<WayfireToplevel::impl*>(data);
    impl->set_workspace(ws);
}

static void handle_xfce_workspace_leave(void *data,
    xfce_foreign_toplevel_handle_v1*, ext_workspace_handle_v1 *ws)
{
    auto impl = static_cast<WayfireToplevel::impl*>(data);
    if (impl->get_workspace() == ws)
    {
        impl->set_workspace(nullptr);
    }
}

namespace
{
struct xfce_foreign_toplevel_handle_v1_listener xfce_handle_v1_impl = {
    .state           = [] (void*, xfce_foreign_toplevel_handle_v1*, wl_array*) {},
    .icon_name       = [] (void*, xfce_foreign_toplevel_handle_v1*, const char*) {},
    .icon_size       = [] (void*, xfce_foreign_toplevel_handle_v1*, uint32_t, uint32_t) {},
    .no_icon         = [] (void*, xfce_foreign_toplevel_handle_v1*) {},
    .workspace_enter = handle_xfce_workspace_enter,
    .workspace_leave = handle_xfce_workspace_leave,
};
}

/* Icon loading functions */
namespace IconProvider
{
using Icon = Glib::RefPtr<Gio::Icon>;

namespace
{
std::string tolower(std::string str)
{
    for (auto& c : str)
    {
        c = std::tolower(c);
    }

    return str;
}
}

/* Gio::DesktopAppInfo
 *
 * Usually knowing the app_id, we can get a desktop app info from Gio
 * The filename is either the app_id + ".desktop" or lower_app_id + ".desktop" */
Icon get_from_desktop_app_info(std::string app_id)
{
    Glib::RefPtr<Gio::DesktopAppInfo> app_info;

    std::vector<std::string> prefixes = {
        "",
        "org.kde.",
    };

    std::vector<std::string> app_id_variations = {
        app_id,
        tolower(app_id),
    };

    std::vector<std::string> suffixes = {
        "",
        ".desktop"
    };

    for (auto& prefix : prefixes)
    {
        for (auto& id : app_id_variations)
        {
            for (auto& suffix : suffixes)
            {
                if (!app_info)
                {
                    app_info = Gio::DesktopAppInfo::create(prefix + id + suffix);
                }
            }
        }
    }

    if (app_info) // success
    {
        return app_info->get_icon();
    }

    return Icon{};
}

/* Second method: Just look up the built-in icon theme,
 * perhaps some icon can be found there */

void set_image_from_icon(Gtk::Image& image,
    std::string app_id_list, int size, int scale)
{
    std::string app_id;
    std::istringstream stream(app_id_list);

    /* Wayfire sends a list of app-id's in space separated format, other compositors
     * send a single app-id, but in any case this works fine */
    while (stream >> app_id)
    {
        auto icon = get_from_desktop_app_info(app_id);
        std::string icon_name = "unknown";

        if (!icon)
        {
            /* Perhaps no desktop app info, but we might still be able to
             * get an icon directly from the icon theme */
            if (Gtk::IconTheme::get_default()->lookup_icon(app_id, size))
            {
                icon_name = app_id;
            }
        } else
        {
            icon_name = icon->to_string();
        }

        WfIconLoadOptions options;
        options.user_scale = scale;
        set_image_icon(image, icon_name, size, options);

        /* finally found some icon */
        if (icon_name != "unknown")
        {
            break;
        }
    }
}
}
