#ifndef PCMSTANDBY_H__
#define PCMSTANDBY_H__

#include <stdbool.h>

bool accBacklightOff(void);
bool accPreparing(void);
bool accStopRequested(int ticket);
void accStopComplete(int ticket, bool ok);
void accRecordComplete(int round, bool ok);
void accRestartZLink(int round, bool resuming);

void createAccPcmMonitor(void);
void destoryAccPcmMonitor(void);
bool getPcmStandbyStatus(void);
void setPcmStandbyStatus(bool sta);
#endif
