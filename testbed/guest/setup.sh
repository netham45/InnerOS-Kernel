#!/bin/sh
# Ubuntu guest, as the default user (passwordless sudo): the test bed's packages and programs, once, into the golden image.
# Sources arrive in /opt/tb/src (testbed/guest). Stock Ubuntu Mesa: Venus for Vulkan, virgl for OpenGL.
set -eu
sudo -n apt-get -o APT::Update::Error-Mode=any update
sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
  gcc libc6-dev pkg-config libvulkan-dev mesa-vulkan-drivers vulkan-tools mesa-utils libgl-dev libx11-dev \
  weston xwayland x11-utils xauth procps systemd-oomd libgbm-dev libegl-dev libgles-dev libdrm-dev
# systemd-oomd with Ubuntu's defaults (as on a desktop install): it acts on memory pressure and swap, and R5 records what it does
sudo -n systemctl enable --now systemd-oomd
sudo -n usermod -aG render,video "$(id -un)"
# Background package and snap maintenance would change guest memory under the measurements.
for unit in apt-daily.timer apt-daily-upgrade.timer unattended-upgrades.service snapd.service snapd.socket man-db.timer \
            fstrim.timer motd-news.timer update-notifier-download.timer update-notifier-motd.timer; do
    sudo -n systemctl disable --now "$unit" >/dev/null 2>&1 || :
done
cd /opt/tb/src
sudo -n cc -O2 -Wall -Wextra -Werror -o /opt/tb/tb-vkalloc tb-vkalloc.c -lvulkan
sudo -n cc -O2 -Wall -Wextra -Werror -o /opt/tb/tb-gl tb-gl.c -lGL -lX11
sudo -n cc -O2 -Wall -Wextra -Werror -o /opt/tb/tb-hog tb-hog.c
sudo -n cc -O2 -Wall -Wextra -Werror -o /opt/tb/tb-vkwsi tb-vkwsi.c -lvulkan -lX11
sudo -n cc -O2 -Wall -Wextra -Werror -o /opt/tb/tb-gk-blob tb-gk-blob.c
dpkg-query -W -f '${Package} ${Version}\n' mesa-vulkan-drivers libgl1-mesa-dri weston xwayland | sudo -n tee /opt/tb/packages.txt
sudo -n apt-get clean
sync
echo SETUP_OK
