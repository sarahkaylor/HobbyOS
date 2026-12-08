#ifndef HOBBYOS_INSTALLER_WIZARD_H
#define HOBBYOS_INSTALLER_WIZARD_H

#include "install_engine.h"

typedef struct wizard_options {
  int mock_disks;
  int dry_run;
} wizard_options_t;

typedef enum wizard_exit_action {
  WIZARD_EXIT_NONE = 0,
  WIZARD_EXIT_SHELL = 1,
  WIZARD_EXIT_REBOOT = 2,
  WIZARD_EXIT_POWEROFF = 3,
  WIZARD_EXIT_ERROR = 4
} wizard_exit_action_t;

/* Run the 8-step interactive curses installation wizard. */
wizard_exit_action_t wizard_run(install_config_t *cfg, const wizard_options_t *opts);

/* Validation helpers (also usable in CLI/unit tests). */
int wizard_validate_hostname(const char *host);
int wizard_validate_ipv4(const char *ip);
int wizard_validate_username(const char *user);
int wizard_populate_mock_disks(install_disk_info_t *out, int max_disks);

#endif /* HOBBYOS_INSTALLER_WIZARD_H */
