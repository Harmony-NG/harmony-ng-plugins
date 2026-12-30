#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "plugin.h"
#include "lookup.h"
#include "ep.h"
#include "ep_model.h"

int main(void) {
    assert(!model_is_business("EPSON QB1000B/QB1000W"));
    assert(!model_is_business("EPSON LS12000"));
    assert(!model_is_business("EPSON EH-TW7100"));
    assert(!model_is_business("EPSON Home Cinema 3800"));
    assert(model_is_business("EPSON EB-L200F"));
    assert(model_is_business("EPSON EB-2250U"));
    assert(model_is_business("EPSON PowerLite 1795F"));
    assert(model_is_business("EPSON BrightLink 725Wi"));
    assert(!model_is_business(""));
    assert(!model_is_business("ACME EB-1"));
    for (int i = 0; i < N_CMODES; i++) assert(model_offers(0, &s_cmodes[i]));
    assert(!model_offers(1, &s_cmodes[cmode_by_name("THX")]));
    assert(model_offers(1, &s_cmodes[cmode_by_name("Cinema")]));
    assert(model_offers(1, &s_cmodes[cmode_by_name("Presentation")]));
    assert(N_CMODES == 16);
    puts("model table ok");
    return 0;
}
