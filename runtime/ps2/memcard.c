/* Memory cards behind SIO2 (stand-in until the card protocol is written):
 * no card is inserted, so every answer is 0xFF. */
#include "iop.h"

void mc_reset(void) {}
int mc_xfer(int port, const uint8_t *tx, int txn, uint8_t *rx, int rxn) { (void)port; (void)tx; (void)txn; (void)rx; (void)rxn; return 0; }
