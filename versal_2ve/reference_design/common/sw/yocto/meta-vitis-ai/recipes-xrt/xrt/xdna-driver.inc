REPO = "gitsm://github.com/amd/xdna-driver;protocol=https"
BRANCHARG = "${@['nobranch=1', 'branch=${BRANCH}'][d.getVar('BRANCH', True) != '']}"
SRC_URI = "${REPO};${BRANCHARG};name=xdna"

BRANCH = "vai_6.4"
SRCREV_xdna = "706cb2e5b1850167b6ee3d6ef63e40533c07f151"
