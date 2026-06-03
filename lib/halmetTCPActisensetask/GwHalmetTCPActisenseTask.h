#ifndef _GWHALMETTCPACTISENSETASK_H
#define _GWHALMETTCPACTISENSETASK_H

#include "GwApi.h"

#ifdef BOARD_HALMET
#ifdef TCP_ACTISENSE_ENABLED

void tcpActisenseInit(GwApi *api);

// Init after stream channels
DECLARE_INITFUNCTION_ORDER(tcpActisenseInit, 210);

#endif  // TCP_ACTISENSE_ENABLED
#endif  // BOARD_HALMET

#endif  // _GWHALMETTCPACTISENSETASK_H
