#!/usr/bin/env bash

readonly WORK_DIR="/mydata"
readonly REPO_NAME="RDMA-DC"
readonly SSH_EMAIL="1293516092@qq.com"
# node0's public key; lets node0 log in to every node that runs this script.
# Update it when a new experiment gives node0 a new key.
readonly NODE0_PUBKEY="ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIAkDeapCRFBjyyBmPDYeBwE7SpQOioHuL9ORY3NmCA8S 1293516092@qq.com"

sudo apt-get update
sudo apt-get install -y cmake git openssh-client python3-pip python3-pandas python3-matplotlib wget \
    g++ make libibverbs-dev ibverbs-providers ibverbs-utils perftest

mkdir -p "$HOME/.ssh"
chmod 700 "$HOME/.ssh"
sudo chmod -R 777 "$WORK_DIR"

if [[ -z "$(find "$HOME/.ssh" -maxdepth 1 -type f -name '*.pub' -print -quit)" ]]; then
    echo "No SSH public key found; generating an Ed25519 key."
    ssh-keygen -t ed25519 -C "$SSH_EMAIL" -f "$HOME/.ssh/id_ed25519" -N ""
    chmod 600 "$HOME/.ssh/id_ed25519"
    chmod 644 "$HOME/.ssh/id_ed25519.pub"
else
    echo "An SSH public key already exists; skipping key generation."
fi

# Let node0 log in to this node
touch "$HOME/.ssh/authorized_keys"
chmod 600 "$HOME/.ssh/authorized_keys"
if ! grep -qxF "$NODE0_PUBKEY" "$HOME/.ssh/authorized_keys"; then
    # The leading newline protects a last line that has no line ending
    printf '\n%s\n' "$NODE0_PUBKEY" >> "$HOME/.ssh/authorized_keys"
    echo "Authorized node0's SSH key."
fi
if [[ "$(hostname -s)" == "node0" ]] && ! grep -qsF "$NODE0_PUBKEY" "$HOME"/.ssh/*.pub; then
    echo "WARNING: NODE0_PUBKEY in install.sh is outdated. Set it to this node's key:"
    cat "$HOME"/.ssh/*.pub
fi

cd "$WORK_DIR"

# Clone or update repo
if [ -d "$REPO_NAME" ]; then
    echo "Directory $REPO_NAME exists."
    echo "Starting git pull in $REPO_NAME..."
    # Use subshell to avoid changing current directory permanently
    (cd "$REPO_NAME" && git pull)
else
    echo "Directory $REPO_NAME does not exist."
    echo "Starting git clone..."
    if ! git clone "git@github.com:yindazhang/$REPO_NAME.git"; then
        echo "SSH clone failed, trying HTTPS..."
            git clone "https://github.com/yindazhang/$REPO_NAME.git"
    fi
fi
