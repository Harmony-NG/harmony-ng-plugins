/* Questions from sonos-browser (Hub supplies app and slot). Player and row start at zero.
 *   now(player): cached room, players, t0 (status), t1 (title), t2 (artist).
 *   browse(player, page, section, digits): page 0..100 of Favourites or Playlists,
 *     or Search with 1..6 keypad digits. Returns room, players, t0..t3, more,
 *     mask (bit per playable row) and token. A new browse replaces the shared page.
 *   play(token, row): same slot, one use within two minutes. Returns playing=1
 *     after Play succeeds. A slow play can continue after the reply deadline.
 */
struct selection {
    char uri[sizeof s_fav_uri], md[sizeof s_fav_md], title[52];
};
static struct {
    plg_msg_t request;
    struct selection row[4];
    int playlist, count, skip, play, retried_read;
    long token, track, slot;
    int player, page;
    char host[64];
    int port;
    char digits[8], uuid[40];
    uint64_t deadline, expires;
} browser;

static void finish_browser(const char *data) {
    if (!browser.request.id[0]) return job_end(); /* already answered */
    char response[512];
    snprintf(response, sizeof response, "{\"id\":\"%s\",\"ok\":true,\"data\":{%s}}",
             browser.request.id, data);
    plg_hub_sendto(s_sock, response);
    browser.request.id[0] = 0;
    job_end();
}

static void display_title(char *out, const char *input);

static void send_page(int more) {
    char data[400], room[128];
    snprintf(room,sizeof room,"%s",s_cur.room[0]?s_cur.room:browser.host);
    display_title(room,room);
    unsigned random;
    if (plg_random(&random, sizeof random)) return job_end();
    browser.token = 1 + random % 1000000000;
    browser.expires = plg_mono_ms() + 120000;
    snprintf(browser.uuid, sizeof browser.uuid, "%s", s_cur.puuid);
    int mask = 0;
    for (int i = 0; i < browser.count; i++) if (*browser.uuid && *browser.row[i].uri) mask |= 1 << i;
    snprintf(data, sizeof data, "\"more\":%d,\"token\":%ld,\"mask\":%d", more, browser.token, mask);
    for (int i = 0; i < browser.count; i++) {
        size_t n = strlen(data);
        snprintf(data+n, sizeof data-n, ",\"t%d\":\"%s\"", i, browser.row[i].title);
    }
    size_t used=strlen(data);
    snprintf(data+used,sizeof data-used,",\"room\":\"%s\",\"players\":%d",room,nplayers);
    finish_browser(data);
}

static int matches_title(const char *title) {
    char numbers[256];
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)title; *p && n < sizeof numbers-1; p++) {
        int c = tolower(*p);
        if (c >= 'a' && c <= 'z') numbers[n++] = "22233344455566677778889999"[c-'a'];
        else if (isdigit(c)) numbers[n++] = c;
    }
    numbers[n] = 0;
    return strstr(numbers, browser.digits) != NULL;
}

static void browser_refuse(const char *reason) {
    plg_reply(s_sock,&browser.request,0,reason);
    browser.request.id[0]=0;
    job_end();
}

static void display_title(char *out, const char *input) {
    char title[52];
    size_t size=strlen(input);
    size_t end=size;
    if (end>=sizeof title) {
        end=sizeof title-4;
        while (((unsigned char)input[end]&192)==128) end--;
    }
    memcpy(title,input,end);
    title[end]=0;
    if (size>end) strcat(title,"...");
    for (unsigned char *q=(unsigned char *)title; *q; q++)
        if (*q < 32 || *q=='"' || *q=='\\' || *q=='@') *q=' ';
    strcpy(out,title);
}

static void browse_step(int st, const char *resp) {
    if (browser.play) {
        if (st == 0) {
            if (!s_topo_at || !*browser.uuid || strcmp(browser.uuid,s_cur.puuid)) return browser_refuse("Check speaker");
            if (strcmp(s_cur.puuid,s_cur.cuuid)) return browser_refuse("Ungroup speaker first");
            for (int i=0;i<s_nm;i++)
                if (!s_m[i].invisible && !strcmp(s_m[i].coord,s_cur.puuid) &&
                    strcmp(s_m[i].uuid,s_cur.puuid)) return browser_refuse("Ungroup speaker first");
            struct selection *r = &browser.row[browser.play-1];
            strcpy(s_fav_uri,r->uri);
            strcpy(s_fav_md,r->md);
            strcpy(s_fav_title,r->title);
        }
        if (st && !strcmp(s_req.action,"Play")) return finish_browser("\"playing\":1");
        if (st == 1 && !strcmp(s_req.action,"AddURIToQueue")) {
            browser.track = tag_long(resp,"FirstTrackNumberEnqueued",0);
            if (browser.track < 1) return job_end();
            s_job.step = 3;
            st = 2; /* preserve existing tracks */
        }
        if (st == 3) {
            soap(1, AVT, "Seek", "<InstanceID>0</InstanceID><Unit>TRACK_NR</Unit><Target>%ld</Target>", browser.track);
            return;
        }
        play_fav(st,resp);
        return;
    }
    if (st) {
        long total = tag_long(resp,"TotalMatches",-1);
        char *p = strstr(s_in,"<Result>");
        char *end = p ? strstr(p,"</Result>") : NULL;
        if (!end || total < 0) return job_end();
        *end = 0;
        xml_unescape(p);
        int before = s_job.idx;
        while ((p = strstr(p,browser.playlist ? "<container " : "<item "))) {
            end = strstr(p,browser.playlist ? "</container>" : "</item>");
            if (!end) return job_end();
            *end = 0;
            char *item = p;
            p = end+1;
            s_job.idx++;
            char title[256];
            xml_tag(item,"dc:title",title,sizeof title);
            xml_unescape(title);
            if (!matches_title(title)) continue;
            if (browser.skip) { browser.skip--; continue; }
            if (browser.count == 4) return send_page(browser.page < 100);
            struct selection *r = &browser.row[browser.count++];
            display_title(r->title,title);
            if (xml_tag(item,"res",r->uri,sizeof r->uri) ||
                xml_tag(item,"r:resMD",r->md,sizeof r->md)) *r->uri=0;
        }
        if (s_job.idx >= total) {
            if (browser.playlist || !browser.digits[0]) return send_page(0);
            browser.playlist=1;
            s_job.idx=0;
        } else if (before==s_job.idx) return job_end();
    }
    soap(0, CD, "Browse", "<ObjectID>%s</ObjectID><BrowseFlag>BrowseDirectChildren</BrowseFlag>"
         "<Filter>*</Filter><StartingIndex>%d</StartingIndex><RequestedCount>8</RequestedCount>"
         "<SortCriteria></SortCriteria>",browser.playlist?"SQ:":"FV:2",s_job.idx);
}

static void browser_request(const char *buf, plg_msg_t *m) {
    char app[64], ask[64], section[32], digits[16];
    plg_json_str(buf,"app",app,sizeof app);
    plg_json_str(buf,"ask",ask,sizeof ask);
    long slot=plg_json_int(buf,"slot",0);
    if (strcmp(app,"sonos-browser") || strcmp(m->action,"ask") || slot < 1 || slot > 6 ||
        !m->id[0] || strspn(m->id,"0123456789-")!=strlen(m->id)) goto refuse;
    if (!strcmp(ask,"now")) {
        long player=plg_json_int(buf,"player",0);
        if (player<0 || player>=nplayers) goto refuse;
        state_t *d=state_find(players[player].id);
        if (!d) {
            plg_reply(s_sock,m,0,"Enable Sonos state reporting");
            return;
        }
        char name[64],title[52],artist[52],response[448];
        const char *status=d->available && d->playing ? d->playing : "Unknown";
        strcpy(name,d->job.host);
        display_title(name,name);
        display_title(title,d->available ? d->title : "");
        display_title(artist,d->available ? d->artist : "");
        snprintf(response,sizeof response,"{\"id\":\"%s\",\"ok\":true,\"data\":{"
                 "\"players\":%d,\"room\":\"%s\",\"t0\":\"%s\",\"t1\":\"%s\",\"t2\":\"%s\"}}",
                 m->id,nplayers,name,status,title,artist);
        plg_hub_sendto(s_sock,response);
        return;
    }
    if ((s_phase != PH_IDLE && !is_state()) || s_qlen || s_vol.arg || s_seek.arg || s_scan.active) {
        plg_reply(s_sock,m,0,"busy");
        return;
    }
    if (!strcmp(ask,"browse")) {
        long page=plg_json_int(buf,"page",-1);
        plg_json_str(buf,"section",section,sizeof section);
        plg_json_str(buf,"digits",digits,sizeof digits);
        long player=plg_json_int(buf,"player",0);
        if (player<0 || player>=nplayers) {
            plg_reply(s_sock,m,0,"Check Sonos device settings");
            return;
        }
        if (page<0 || page>100 || strlen(digits)>6 || strspn(digits,"0123456789")!=strlen(digits) ||
            (digits[0] ? strcmp(section,"Search") : (strcmp(section,"Favourites") && strcmp(section,"Playlists")))) goto refuse;
        memset(&browser,0,sizeof browser);
        browser.player=player;
        browser.slot=slot;
        strcpy(browser.host,players[player].host);
        browser.port=players[player].port;
        browser.page=page;
        browser.skip=page*4;
        browser.playlist=!strcmp(section,"Playlists");
        strcpy(browser.digits,digits);
    } else if (!strcmp(ask,"play")) {
        long row=plg_json_int(buf,"row",-1);
        if (slot!=browser.slot || browser.player>=nplayers ||
            strcmp(browser.host,players[browser.player].host) || browser.port!=players[browser.player].port ||
            !browser.token || browser.token!=plg_json_int(buf,"token",0) ||
            plg_mono_ms()>=browser.expires || row<0 || row>=browser.count || !*browser.row[row].uri) goto refuse;
        browser.play=row+1;
        browser.token=0;
        s_topo_at=0;
    } else goto refuse;
    if (s_phase != PH_IDLE) { /* interrupt a state read just as a key does */
        req_close();
        s_phase = PH_IDLE;
    }
    browser.request=*m;
    browser.deadline=plg_mono_ms()+4600;
    job_t job={.cmd=C_BROWSER,.port=browser.port};
    strcpy(job.host,browser.host);
    begin(&job);
    return;
refuse:
    plg_reply(s_sock,m,0,"invalid or expired selection");
}

static void browser_failed(void) {
    if (browser.request.id[0]) plg_reply(s_sock,&browser.request,0,
        !browser.play ? "Library read failed. Retry" :
        !s_job.step ? "Cannot check speaker" : "Check queue before retry");
    browser.request.id[0]=0;
}

/* The gateway waits five seconds. Stop reads at the deadline, but once a play
 * has started, let its SOAP requests finish under their own timeouts. */
static void browser_timeout(void) {
    if (browser.play && s_job.step) {
        plg_reply(s_sock, &browser.request, 0, "Still starting. Check queue before retry");
        browser.request.id[0] = 0;
    } else {
        req_close();
        job_end();
    }
}
