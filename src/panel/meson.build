widget_sources = ['widgets/battery.cpp',
                  'widgets/menu.cpp',
                  'widgets/clock/clock.cpp',
                  'widgets/clock/weather.cpp',
                  'widgets/command-output.cpp',
                   'widgets/launchers.cpp',
                   'widgets/spacing.cpp',
                  'widgets/separator.cpp',
                  'widgets/language.cpp',
                  'widgets/window-list/window-list.cpp',
                  'widgets/window-list/toplevel.cpp',
                  'widgets/notifications/daemon.cpp',
                  'widgets/notifications/single-notification.cpp',
                  'widgets/notifications/notification-info.cpp',
                  'widgets/notifications/notification-center.cpp',
                  'widgets/tray/watcher.cpp',
                  'widgets/tray/tray.cpp',
                  'widgets/tray/item.cpp',
                  'widgets/tray/host.cpp',
                  'widgets/backlight/backlight.cpp',
                  'widgets/backlight/sysfs.cpp']

deps = [gtkmm, wayland_client, libutil, wf_protos, wfconfig, gtklayershell, xkbregistry, json,  dbusmenu_gtk, mateweather]

if ddcutil.found()
  widget_sources += 'widgets/backlight/ddcutil.cpp'
  deps += ddcutil
else
  message('Libddcutil not found, light widget will not support external monitors.')
endif

if libpulse.found()
  widget_sources += 'widgets/volume.cpp'
  deps += [libpulse, libgvc]
endif

executable('wf-panel', ['panel.cpp'] + widget_sources,
        dependencies: deps,
        install: true)
