#ifndef WAYFIRE_PANEL_TOPLEVEL_HPP
#define WAYFIRE_PANEL_TOPLEVEL_HPP

#include <memory>
#include <vector>
#include <gtkmm/box.h>
#include <cairomm/refptr.h>
#include <cairomm/context.h>
#include <wlr-foreign-toplevel-management-unstable-v1-client-protocol.h>

#include "window-list.hpp"

class WayfireWindowList;
class WayfireWindowListBox;

/* WayfireWindowList instances that are still alive. Protocol listeners must
 * never hold raw pointers to instances or their impls (the compositor objects
 * they are attached to outlive them after a monitor switch), so all dispatch
 * is routed through this list instead. */
extern std::vector<WayfireWindowList*> live_window_lists;

enum WayfireToplevelState
{
    WF_TOPLEVEL_STATE_ACTIVATED = (1 << 0),
    WF_TOPLEVEL_STATE_MAXIMIZED = (1 << 1),
    WF_TOPLEVEL_STATE_MINIMIZED = (1 << 2),
};

/* Represents a single opened toplevel window.
 * It displays the window icon on all outputs' docks that it is visible on */
class WayfireToplevel
{
  public:
    WayfireToplevel(WayfireWindowList *window_list, zwlr_foreign_toplevel_handle_v1 *handle,
        bool defer_xfce_bridge = false);

    /* Create the xfce bridge handle for this toplevel. Must be deferred when
     * the toplevel was created during the initial registry roundtrip: the
     * ext-workspace resources of the client do not exist yet at that point,
     * and the compositor could not report the window's workspace. */
    void init_xfce_bridge();

    uint32_t get_state();
    void set_width(int pixels);
    zwlr_foreign_toplevel_handle_v1 *get_parent();
    void set_parent(zwlr_foreign_toplevel_handle_v1*);
    std::vector<zwlr_foreign_toplevel_handle_v1*>& get_children();

    /** Recompute whether the button should be added to or removed from the box */
    void update_visibility();
    /** Update the workspace this toplevel is currently on */
    void set_workspace(ext_workspace_handle_v1 *ws);
    ext_workspace_handle_v1 *get_workspace();

    /* Setters used by the static protocol listeners (routed by handle) */
    void set_title(std::string title);
    void set_app_id(std::string app_id);
    void set_state(uint32_t state);
    void handle_output_enter(wl_output *output);
    void handle_output_leave(wl_output *output);
    WayfireWindowList *get_window_list();

    ~WayfireToplevel();

    class impl;

  private:
    std::unique_ptr<impl> pimpl;
};

#endif /* end of include guard: WAYFIRE_PANEL_TOPLEVEL_HPP */
