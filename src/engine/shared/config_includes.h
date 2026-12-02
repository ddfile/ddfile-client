// This file can be included several times.

#ifndef SET_CONFIG_DOMAIN
#error "SET_CONFIG_DOMAIN macro not defined"
#define SET_CONFIG_DOMAIN(CONFIGDOMAIN) ;
#endif

SET_CONFIG_DOMAIN(ConfigDomain::DDNET)
#include "config_variables.h"

SET_CONFIG_DOMAIN(ConfigDomain::TCLIENT)
#include "config_variables_tclient.h"

SET_CONFIG_DOMAIN(ConfigDomain::BESTCLIENT)
#include "config_variables_bestclient.h"
SET_CONFIG_DOMAIN(ConfigDomain::DDFILEVIEWER)
MACRO_CONFIG_INT(ClDdfileViewerTeamRank, cl_ddfile_viewer_teamrank, 0, 0, 1, CFGFLAG_CLIENT | CFGFLAG_SAVE, "Prefer the team rank replay in the DDFile Viewer")
MACRO_CONFIG_INT(ClDdfileViewerSource, cl_ddfile_viewer_source, 0, 0, 1, CFGFLAG_CLIENT | CFGFLAG_SAVE, "Select DDNet or DDFile in the DDFile Viewer")
