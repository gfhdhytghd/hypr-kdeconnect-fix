set(portal_file "${HKCF_BUILD_DIR}/hypr-kdeconnect.portal")
set(dbus_service_file "${HKCF_BUILD_DIR}/org.freedesktop.impl.portal.desktop.hypr_kdeconnect.service")
set(systemd_service_file "${HKCF_BUILD_DIR}/hypr-kdeconnect-portal.service")

foreach(path IN LISTS portal_file dbus_service_file systemd_service_file)
  if(NOT EXISTS "${path}")
    message(FATAL_ERROR "missing generated metadata file: ${path}")
  endif()
endforeach()

file(READ "${portal_file}" portal_content)
if(NOT portal_content MATCHES "Interfaces=org\\.freedesktop\\.impl\\.portal\\.RemoteDesktop;")
  message(FATAL_ERROR "portal metadata does not expose RemoteDesktop")
endif()
if(portal_content MATCHES "ScreenCast|Screenshot|GlobalShortcuts")
  message(FATAL_ERROR "portal metadata exposes interfaces outside the intended RemoteDesktop scope")
endif()
foreach(desktop wlroots Hyprland sway Wayfire river phosh niri labwc umbriel)
  if(NOT portal_content MATCHES "(^|[=;])${desktop}(;|$)")
    message(FATAL_ERROR "portal metadata does not include compatible desktop id: ${desktop}")
  endif()
endforeach()

file(READ "${dbus_service_file}" dbus_service_content)
string(REGEX MATCH "(^|\n)Exec=([^\n]+)" dbus_exec_line "${dbus_service_content}")
string(REPLACE "\\\\" "\\" dbus_exec "${CMAKE_MATCH_2}")
separate_arguments(dbus_exec UNIX_COMMAND "${dbus_exec}")
set(expected_exec "${HKCF_INSTALL_FULL_BINDIR}/hypr-kdeconnect-portal")
if(NOT dbus_exec STREQUAL expected_exec)
  message(FATAL_ERROR "D-Bus service Exec does not match install bindir: expected ${expected_exec}")
endif()
if(NOT dbus_service_content MATCHES "SystemdService=hypr-kdeconnect-portal\\.service")
  message(FATAL_ERROR "D-Bus service does not point at the hardened systemd user unit")
endif()

file(READ "${systemd_service_file}" systemd_service_content)
string(REPLACE "\\" "\\\\" expected_systemd "${expected_exec}")
string(REPLACE "\"" "\\\"" expected_systemd "${expected_systemd}")
string(REPLACE "%" "%%" expected_systemd "${expected_systemd}")
string(FIND "${systemd_service_content}" "\nExecStart=:\"${expected_systemd}\"\n" exec_start)
if(exec_start LESS 0)
  string(FIND "${systemd_service_content}" "\nExecStart=:/bin/sh -c \"exec \\\"$1\\\"\" sh \"${expected_systemd}\"\n" exec_start)
  if(exec_start LESS 0)
    message(FATAL_ERROR "systemd ExecStart does not quote the install path")
  endif()
endif()
foreach(required
  "Type=dbus"
  "BusName=org.freedesktop.impl.portal.desktop.hypr_kdeconnect"
  "NoNewPrivileges=true"
  "RestrictAddressFamilies=AF_UNIX"
  "RestrictNamespaces=true"
  # The first filter sets the default action. Require the allow list first.
  "SystemCallFilter=@system-service
SystemCallFilter=~@privileged @resources @mount @obsolete @clock @module @reboot @swap @raw-io @debug @cpu-emulation"
  "SystemCallErrorNumber=EPERM"
)
  if(NOT systemd_service_content MATCHES "(^|\n)${required}(\n|$)")
    message(FATAL_ERROR "systemd unit missing expected hardening or bus setting: ${required}")
  endif()
endforeach()
# In a user instance each of these implies PrivateUsers=, which breaks the
# /proc/<pid>/exe check used for fallback callers (see docs/deskflow.md).
foreach(forbidden PrivateTmp ProtectSystem ProtectHome PrivateUsers)
  if(systemd_service_content MATCHES "(^|\n)${forbidden}=")
    message(FATAL_ERROR "systemd unit must not set ${forbidden}=: it hides client /proc/<pid>/exe")
  endif()
endforeach()
