#!/bin/bash
set -eu

if [ "$(id -u)" -ne 0 ]; then
    echo 'root privileges required' >&2
    exit 1
fi

copy_sl_config() {
	if [ -d "/opt/blueshift/Themes/Simply Love.old/$1" ]; then
		# Don't overwrite any existing files.
		# This lets us retain the updated readmes and other files that come with the new release.
		cp -r -n "/opt/blueshift/Themes/Simply Love.old/$1" "/opt/blueshift/Themes/Simply Love/$1"
		return
	elif [ -f "/opt/blueshift/Themes/Simply Love.old/$1" ]; then
		cp "/opt/blueshift/Themes/Simply Love.old/$1" "/opt/blueshift/Themes/Simply Love/$1"
	fi
}

cd "$(dirname "$0")"

# Move the old SL release out of the way
[ -d /opt/blueshift/Themes/Simply\ Love ] && mv /opt/blueshift/Themes/Simply\ Love{,.old}

# Install Blue Shift
[ -d /opt ] || install -d -m 755 -o root -g root /opt
cp -R --preserve=mode,timestamps blueshift /opt
ln -sf /opt/blueshift/blueshift.desktop /usr/share/applications

# Copy persistent files over from the old SL folder
if [ -d /opt/blueshift/Themes/Simply\ Love.old ]; then
	copy_sl_config Other/SongManager\ PreferredCourses.txt
	copy_sl_config Other/SongManager\ PreferredSongs.txt
	copy_sl_config Modules

	rm -rf /opt/blueshift/Themes/Simply\ Love.old
fi
