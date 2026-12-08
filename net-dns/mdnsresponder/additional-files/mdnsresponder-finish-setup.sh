#!/bin/sh

# for our pid file
install -d -m 755 -o 0 -g 0 `finddir B_SYSTEM_VAR_DIRECTORY`/run

# The launch_daemon reads its jobs at boot (user session jobs at login)
# only. When the package is installed on a running system, start mdnsd once
# now, so that DNS-SD works without a reboot. Run it like the launch job
# does: as a daemon, mdnsd logs through syslog and crashed in it at
# shutdown, once the syslog daemon was gone.
if launch_roster info x-vnd.mdnsresponder-mdnsd 2>&1 | grep -q "Name not found" \
		&& [ -z "`ps | grep '/mdnsd' | grep -v grep`" ]; then
	`finddir B_SYSTEM_BIN_DIRECTORY`/mdnsd -debug > /dev/null 2>&1 &
fi
