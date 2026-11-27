#!/usr/bin/env bash

set -euo pipefail
##################################################################################################################
# Author    : Erik Dubois
# Website   : https://www.erikdubois.be
# Website   : https://www.alci.online
# Website   : https://www.ariser.eu
# Website   : https://www.arcolinux.info
# Website   : https://www.arcolinux.com
# Website   : https://www.arcolinuxd.com
# Website   : https://www.arcolinuxb.com
# Website   : https://www.arcolinuxiso.com
# Website   : https://www.arcolinuxforum.com
##################################################################################################################
#
#   DO NOT JUST RUN THIS. EXAMINE AND JUDGE. RUN AT YOUR OWN RISK.
#
##################################################################################################################
#tput setaf 0 = black
#tput setaf 1 = red
#tput setaf 2 = green
#tput setaf 3 = yellow
#tput setaf 4 = dark blue
#tput setaf 5 = purple
#tput setaf 6 = cyan
#tput setaf 7 = gray
#tput setaf 8 = light blue
##################################################################################################################

# reset - commit your changes or stash them before you merge
# git reset --hard - personal alias - grh

repo_root=$(git rev-parse --show-toplevel 2>/dev/null) || {
	echo "Error: this script must be run inside a Git repository." >&2
	exit 1
}
cd "$repo_root"

current_branch=$(git branch --show-current)
if [[ -z "$current_branch" ]]; then
	echo "Error: cannot push while HEAD is detached." >&2
	exit 1
fi

echo "Deleting the work folder if one exists"
if [[ -d "$repo_root/work" ]]; then
	rm -rf -- "$repo_root/work"
fi

# checking if I have the latest files from github
echo "Checking for newer files online first"
if git rev-parse --abbrev-ref '@{upstream}' >/dev/null 2>&1; then
	git pull --rebase --autostash
else
	echo "No upstream configured for $current_branch; skipping pull."
fi

# Below command will backup everything inside the project folder
git add --all .

# Committing to the local repository with a message containing the time details and commit text

if git diff --cached --quiet; then
	echo "No changes to commit."
else
	echo "####################################"
	echo "Write your commit comment!"
	echo "####################################"
	read -r input

	if [[ -z "${input//[[:space:]]/}" ]]; then
		echo "Error: commit comment cannot be empty." >&2
		exit 1
	fi
	git commit -m "$input"
fi

# Push the local files to github

echo "Pushing $current_branch"
git push --set-upstream origin "$current_branch"

echo "################################################################"
echo "###################    Git Push Done      ######################"
echo "################################################################"
