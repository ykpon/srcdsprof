/* libcurl's stable C ABI. No shell, external helper or detached worker. */
#include <curl/curl.h>
static pthread_t worker;
static char receipt[33];
static size_t received;

static size_t collect(char *data,size_t size,size_t count,void *unused)
{
    (void)unused;
    size_t len=size*count;
    if (len>32-received) return 0;
    memcpy(receipt+received,data,len);
    received+=len;
    return len;
}

static void *send_report(void *unused)
{
    (void)unused;
    receipt[0]=0;
    const char *body=prof_payload();
    if (!body) return NULL;
    // NSS loads softokn dynamically. On CentOS its sqlite dependency
    // may only be reachable through the extension's library search path.
    void *sqlite=dlopen("libsqlite3.so.0",RTLD_LAZY|RTLD_LOCAL);
    CURL *c=curl_easy_init();
    if (!c) {if (sqlite) dlclose(sqlite);return NULL;}
    struct curl_slist *headers=curl_slist_append(NULL,"Content-Type: application/json");
    curl_easy_setopt(c,CURLOPT_URL,"https://amxprof.hmm.su/api/reports");
    curl_easy_setopt(c,CURLOPT_HTTPHEADER,headers);
    curl_easy_setopt(c,CURLOPT_POSTFIELDS,body);
    curl_easy_setopt(c,CURLOPT_WRITEFUNCTION,collect);
    curl_easy_setopt(c,CURLOPT_NOSIGNAL,1L);
    curl_easy_setopt(c,CURLOPT_CONNECTTIMEOUT,5L);
    curl_easy_setopt(c,CURLOPT_TIMEOUT,15L);
    for (unsigned attempt=0;attempt<3;attempt++) {
        received=0;
        long code=0;
        CURLcode result=curl_easy_perform(c);
        curl_easy_getinfo(c,CURLINFO_RESPONSE_CODE,&code);
        if (result==CURLE_OK && (code==200 || code==201) && received==32) break;
        receipt[0]=0;
        if (code>=400 && code<500 && code!=429) break;
    }
    curl_slist_free_all(headers);
    curl_easy_cleanup(c);
    if (sqlite) dlclose(sqlite);
    return NULL;
}

static void begin_upload(void)
{
    if (pthread_create(&worker,NULL,send_report,NULL)) prof_complete(NULL);
}
static void finish_upload(int wait)
{
    if (!uploading) return;
    int err=wait?pthread_join(worker,NULL):pthread_tryjoin_np(worker,NULL);
    if (!err) prof_complete(receipt);
}
