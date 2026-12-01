#!/bin/sh
# ssh-setup.sh "<your ssh public key>"  : key-only root login over SSH (no passwords).
# Generate a key on your computer first: ssh-keygen -t ed25519 -f ~/.ssh/zm2
set -e
[ -n "$1" ] || { echo 'usage: ssh-setup.sh "ssh-ed25519 AAAA... you@computer"'; exit 2; }
DEBIAN_FRONTEND=noninteractive apt-get install -y -q --no-install-recommends openssh-server
install -d -m700 /root/.ssh
printf '%s\n' "$1" >> /root/.ssh/authorized_keys; chmod 600 /root/.ssh/authorized_keys
printf 'PasswordAuthentication no\nKbdInteractiveAuthentication no\nPermitRootLogin prohibit-password\n' > /etc/ssh/sshd_config.d/zm2.conf
systemctl enable --now ssh; systemctl restart ssh
echo "SSH ready: ssh -i ~/.ssh/zm2 root@<player-ip>"
