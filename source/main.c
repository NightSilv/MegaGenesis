/*
 * MegaGenesis v0.3.5 - emulador de SNES con netplay 1 vs 1 y 2 vs 2 para PS3
 *   PSL1GHT + nucleo libretro Snes9x 2010
 *
 * Se construye sobre la estructura de red de NesNet (copia: NesNet no se toca):
 *   - Lockstep con retraso fijo (delay) sobre TCP, sin servidor, conexion directa host <-> cliente.
 *   - El host crea la sala y recibe un CODIGO NUMERICO de 10 digitos (su IP publica; el puerto sale de config.txt).
 *   - 2 vs 2: cada PS3 aporta 2 mandos locales; el host = jugadores 1 y 2, el que se une = jugadores 3 y 4.
 *     El nucleo recibe un multitap en el puerto 2 (Super Bomberman 3, etc.).
 *   - Los juegos con chip Super FX se cargan desde la v0.3.4 (antes se rechazaban).
 *   - v0.3.5: capturas con L2 (PNG comprimido), visor de capturas (borrar / copiar a USB) y trucos en SOLO.
 *   - v0.3.6: la captura se guarda en un hilo aparte (el juego ya no se detiene al apretar L2; en online el otro tampoco espera).
 *   - v0.3.7: visor de capturas: R1 marca/desmarca, cuadrado borra las marcadas (o la actual), triangulo copia las marcadas (o todas).
 *
 * Se compila de 2 formas:
 *   -DNESNET_PS3   -> aplicacion real para PS3
 *   -DNESNET_HOST  -> version de pruebas para PC (sin video, mando simulado)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>
#include <ctype.h>

#include "libretro.h"

#ifdef NESNET_PS3
#include <ppu-types.h>
#include <malloc.h>
#include <sys/process.h>
#include <lv2/process.h>
#include <sys/thread.h>
#include <sys/systime.h>
#include <io/pad.h>
#include <rsx/rsx.h>
#include <sysutil/sysutil.h>
#include <sysutil/video.h>
#include <audio/audio.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <net/net.h>
#include <net/netdb.h>
#include <net/netctl.h>
#include <sysmodule/sysmodule.h>
#include <netinet/in.h>
SYS_PROCESS_PARAM(1001, 0x100000);
int closesocket(int s);      /* definida en libnet, pero sin prototipo en las cabeceras */
#else
#include <time.h>
#include <pthread.h>
#include <signal.h>
#include <poll.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#define closesocket close
#endif

#ifndef TCP_NODELAY
#define TCP_NODELAY 1
#endif

/* ------------------------------------------------------------------ */
/* Constantes                                                          */
/* ------------------------------------------------------------------ */
#define DEFAULT_PORT   7781        /* NesNet 7777, SilverSky 7778, Katari 7779: asi conviven en la misma red */
#define SCR_W          320
#define SCR_H          240
#define RING           64
#define MSG_SIZE       20
#define NO_FRAME       0xFFFFFFFFu

/* Modos de juego (el menu y config.txt devuelven siempre estos valores) */
#define MODE_SOLO      0
#define MODE_HOST      1
#define MODE_JOIN      2
#define MODE_ROM       3      /* v1.7: opcion "ELEGIR ROM" del menu (no es un modo de juego) */
#define MODE_OPT       5      /* v1.8.2: opcion "OPCIONES" del menu (pantalla y mandos; no es un modo de juego) */
#define MODE_HOST1     6      /* v0.2: CREAR SALA 1 VS 1 (host = mando 1) */
#define MODE_JOIN1     7      /* v0.2: UNIRSE A SALA 1 VS 1 (el que se une = mando 2) */

/* Version del protocolo de MegaGenesis. NesNet usa 3 y 4: si alguien mezcla programas, el saludo se rechaza. */
/* v0.2.7: suben a 0x5311 / 0x5312 porque aparece el mensaje M_STATE (estado guardado del host + bloque de datos): una v0.2.6 y una
 * v0.2.7 se rechazan en el saludo en vez de desincronizarse. */
/* v0.3.3: suben a 0x5321 / 0x5322 porque la huella (hash) de la imagen cambia: una v0.3.2 y una v0.3.3 se rechazan en el saludo */
/* v0.3.9: suben a 0x5323 / 0x5324 porque aparecen los mensajes M_PADS ("2 EN MANDO 1") y M_GAME (cambio de juego del host): una v0.3.8 y
 * una v0.3.9 se rechazan en el saludo en vez de desincronizarse. */
#define PROTO_VER4     0x5333
#define PROTO_VER2     0x5334   /* v0.2: 1 vs 1 (un 2 vs 2 y un 1 vs 1 se rechazan entre si en el saludo) */

/* v1.7: selector de ROMs. Las ROMs van en USRDIR/roms/ y se reconocen por su cabecera, no por el nombre */
#define ROM_MAX        256
#define ROM_NAMELEN    96

/* Botones SNES: el bit n es el id n de libretro (B=0, Y=1, SELECT=2, START=3, ARRIBA=4, ABAJO=5, IZQ=6, DER=7, A=8, X=9, L=10, R=11) */
#define NB_B      0x001
#define NB_Y      0x002
#define NB_SEL    0x004
#define NB_START  0x008
#define NB_UP     0x010
#define NB_DOWN   0x020
#define NB_LEFT   0x040
#define NB_RIGHT  0x080
#define NB_A      0x100
#define NB_X      0x200
#define NB_L      0x400
#define NB_R      0x800

#define SEGA_DEV_3B_WAYPLAY   RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 3)   /* MDPAD_3B_WAYPLAY (nucleo Genesis Plus GX) */
#define SEGA_DEV_6B_WAYPLAY   RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 4)
#define SEGA_DEV_3B_TEAM      RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 5)
#define SEGA_DEV_6B_TEAM      RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 6)

/* Botones de la interfaz (menus) */
#define UI_UP     0x01
#define UI_DOWN   0x02
#define UI_LEFT   0x04
#define UI_RIGHT  0x08
#define UI_OK     0x10
#define UI_CANCEL 0x20
#define UI_START  0x40
#define UI_SQUARE 0x80             /* v0.3.5: cuadrado (borrar captura) */
#define UI_TRI    0x100            /* v0.3.5: triangulo (copiar a USB) */
#define UI_R1     0x200            /* v0.3.7: R1 (marcar captura) */

/* ------------------------------------------------------------------ */
/* Estado global                                                       */
/* ------------------------------------------------------------------ */
typedef struct {
    char     rom[420];        /* v1.7: ruta de la ROM elegida en el selector (ya no sale de config.txt) */
    char     mode[16];        /* "", "host", "client", "local" */
    char     code[32];
    char     public_ip[32];
    int      delay;           /* 0 = automatico */
    int      port;
    int      res;             /* 0 = la de la TV, 720 = forzar 720p */
    int      render;          /* 0 = GPU (escalado), 1 = CPU directo (sin transferencia GPU) */
    int      zoom;            /* 0 = automatico */
    int      audio;           /* 1 = con sonido (por defecto), 0 = sin sonido */
    int      upnp;            /* v1.6: 1 = el host abre el puerto por UPnP (por defecto), 0 = no */
} Config;

static Config   g_cfg;
static char     g_dir[256] = "/dev_hdd0/game/MEGA00001/USRDIR";
static FILE    *g_log;
static int      g_running = 1;
static const char *g_err = "";

static uint8_t *g_rom;                    /* NULL = ninguna ROM elegida (stand-by) */
static size_t   g_romsz;
static uint32_t g_romcrc;
static char     g_rom_name[ROM_NAMELEN];  /* v1.7: nombre del archivo de la ROM elegida */
static const char *g_rom_why = "";        /* por que no se pudo cargar la ROM (si hay motivo especial) */
static int      g_menu_sel;               /* v1.7: opcion marcada del menu principal */

static uint32_t g_fb[SCR_W * SCR_H];      /* lienzo ARGB */
static int      g_vid_fresh;              /* v0.3.5: 1 = el nucleo entrego una imagen nueva en este cuadro */
static int      g_shot_req;               /* v0.3.5: 1 = hay una captura pedida (L2); se toma justo despues de emular el cuadro */
static uint16_t g_pad[5];                 /* entrada SNES que ve el nucleo (puerto 0 + hasta 4 del multitap) */
static int      g_one;                    /* v0.2: 1 = partida ONLINE 1 vs 1 (1 mando por consola, 2 mandos normales) */
static int      g_proto = PROTO_VER4;     /* protocolo del saludo: PROTO_VER4 (2 vs 2) o PROTO_VER2 (1 vs 1) */
enum { ADP_AUTO = 0, ADP_WAY = 1, ADP_TEAM = 2 };
static int      g_adapter = 1;            /* 2 vs 2: 0 = sin adaptador (J-Cart), 1 = EA 4-Way Play, 2 = Sega Team Player (lo elige el host) */
static const char *const adapter_names[3] = { "J-CART / SIN ADAPTADOR", "4-WAY PLAY (EA)", "TEAM PLAYER (SEGA)" };
static int      g_four;                   /* 1 = partida 2 vs 2 (multitap en el puerto 2), 0 = SOLO con 2 mandos normales */
static int      g_ladp;                   /* v0.3.5: JUEGO LOCAL: adaptador de ESTE juego (0 = ninguno / J-Cart, 1 = 4-Way Play, 2 = Team Player); el online usa g_adapter, no este */
static int      g_ladp_pend;              /* v0.3.5: la opcion elegida en el menu R3 (todavia sin aplicar) */
static int      g_ladp_restart;           /* v0.3.5: 1 = el menu R3 cambio el adaptador: hay que reiniciar el juego con el otro */
static unsigned g_pixfmt = RETRO_PIXEL_FORMAT_RGB565;
static uint32_t g_frame_crc;
/* v0.2.2: la suma de control de cada imagen solo sirve para detectar desincronia ONLINE; en SOLO se omite (costaba ~2,9 ms/cuadro) */
static int g_hash_on = 1;
static int g_hash_now = 1;              /* v0.3.3: online la huella se calcula solo 1 de cada 4 cuadros (en los otros vale 0 en las dos PS3) */
static int      g_core_loaded;

static int      g_net = -1;               /* socket de la partida */
static uint8_t  g_rx[512];
static int      g_rxlen;

/* ------------------------------------------------------------------ */
/* Utilidades                                                          */
/* ------------------------------------------------------------------ */
static uint32_t now_ms(void)
{
#ifdef NESNET_PS3
    u64 s, n;
    sysGetCurrentTime(&s, &n);
    return (uint32_t)(s * 1000ULL + n / 1000000ULL);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
#endif
}

/* v0.2.1: reloj en microsegundos (mismo reloj que now_ms) para el medidor de rendimiento */
static unsigned long long now_us(void)
{
#ifdef NESNET_PS3
    u64 s, n;
    sysGetCurrentTime(&s, &n);
    return (unsigned long long)s * 1000000ULL + (unsigned long long)(n / 1000ULL);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000ULL + (unsigned long long)(ts.tv_nsec / 1000);
#endif
}

static void sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }

static void logf_(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (g_log) { fprintf(g_log, "[%u] %s\n", (unsigned)now_ms(), buf); fflush(g_log); }
#ifdef NESNET_HOST
    fprintf(stderr, "%s\n", buf);
#endif
}

/* ------------------------------------------------------------------ */
/* v0.2.1: medidor de rendimiento. Cada ~2 s escribe en megagenesis.log una linea "rend:" con el tiempo medio por   */
/* cuadro (en ms) de cada parte. Un cuadro de 60 fps dura 16,67 ms: si "trabajo" pasa de eso, la consola no llega. */
/*   nucleo = emulacion pura (CPU/PPU/audio del SNES)   video = convertir la imagen del nucleo a 32 bits            */
/*   hash   = suma de control de la imagen (solo sirve para detectar desincronia online)                           */
/*   dibujo = copiar/escalar a la pantalla (sin contar la espera del vsync)   audio = remuestreo y envio al anillo  */
/*   red    = tiempo esperando al otro jugador (solo online)   espera = tiempo libre esperando el vsync           */
/*   max    = el cuadro mas pesado de la ventana   lentos = cuadros con trabajo > 16,7 ms (de los medidos)         */
/* ------------------------------------------------------------------ */
static unsigned long long pf_run_cur, pf_vcb_cur, pf_hash_cur, pf_draw_cur, pf_wait_cur, pf_pump_cur, pf_net_cur;
static unsigned long long pf_run_s, pf_vcb_s, pf_hash_s, pf_draw_s, pf_wait_s, pf_pump_s, pf_net_s, pf_work_s, pf_max, pf_t0;
static unsigned pf_n, pf_slow, pf_skip;

/* ------------------------------------------------------------------ */
/* v0.2.5: salto de dibujo cuando va atrasado (SOLO y online).                                                      */
/* Si el cuadro actual (emulacion + lo que ya se llevaba) mas el dibujo estimado haria pasar el atraso acumulado de  */
/* SK_TOL, este cuadro NO se dibuja ni se manda a pantalla (la imagen anterior se queda un cuadro mas); el juego, el */
/* audio, los mandos y la red siguen exactamente igual. Nunca se saltan mas de SK_MAX_RUN cuadros seguidos. Solo     */
/* depende de tiempos: no toca el estado de la emulacion ni los mensajes de red.                                    */
/* ------------------------------------------------------------------ */
#define SK_FRAME_US  16667ULL      /* un cuadro a 60 Hz */
#define SK_TOL_US    3000ULL       /* atraso tolerado antes de empezar a saltar dibujos */
#define SK_LAG_MAX   20000ULL      /* tope del atraso acumulado (si la emulacion sola no llega, no crece sin fin) */
#define SK_MAX_RUN   2             /* como maximo 2 cuadros seguidos sin dibujar */
/* sk_lag = atraso acumulado respecto a un cuadro cada 16,67 ms (negativo = adelantado, hasta -SK_TOL_US) */
static long long sk_lag;
static unsigned long long sk_draw_est = 4000;
static unsigned sk_run;
static int sk_on = 1;              /* 0 = nunca saltar (solo pruebas de PC: NESNET_NOSKIP) */

static void sk_reset(void) { sk_lag = 0; sk_run = 0; }

/* partial = tiempo de trabajo de este cuadro hasta ahora (emulacion, hash, audio), sin esperas de red ni de vsync */
static int sk_should_skip(unsigned long long partial)
{
    if (!sk_on || sk_run >= SK_MAX_RUN) return 0;
    return sk_lag + (long long)partial + (long long)sk_draw_est > (long long)(SK_FRAME_US + SK_TOL_US);
}

/* work = trabajo total del cuadro (sin esperas); drew = tiempo medido del dibujo (0 si se salto) */
static void sk_account(unsigned long long work, unsigned long long drew, int skipped)
{
    long long lag = sk_lag + (long long)work - (long long)SK_FRAME_US;
    if (lag < -(long long)SK_TOL_US) lag = -(long long)SK_TOL_US;
    if (lag > (long long)SK_LAG_MAX) lag = (long long)SK_LAG_MAX;
    sk_lag = lag;
    if (skipped) { sk_run++; pf_skip++; }
    else { sk_run = 0; sk_draw_est = (sk_draw_est * 3 + drew) / 4; }
}

static void pf_cur_reset(void)
{
    pf_run_cur = pf_vcb_cur = pf_hash_cur = pf_draw_cur = pf_wait_cur = pf_pump_cur = pf_net_cur = 0;
}

static void pf_window_reset(void)
{
    pf_run_s = pf_vcb_s = pf_hash_s = pf_draw_s = pf_wait_s = pf_pump_s = pf_net_s = pf_work_s = pf_max = 0;
    pf_n = pf_slow = pf_skip = 0;
    pf_t0 = now_us();
    pf_cur_reset();
}

#define PF_MS(x)  (unsigned)((x) / 1000ULL), (unsigned)(((x) % 1000ULL) / 10ULL)

/* tf0 = now_us() al empezar el cuadro (antes de pump()); se llama justo despues de present() */
static void pf_frame_end(unsigned long long tf0)
{
    unsigned long long tf1 = now_us(), tot = tf1 - tf0, idle = pf_wait_cur + pf_net_cur, work, core, draw;
    work = tot > idle ? tot - idle : 0;
    core = pf_run_cur > pf_vcb_cur + pf_hash_cur ? pf_run_cur - pf_vcb_cur - pf_hash_cur : 0;
    draw = pf_draw_cur > pf_wait_cur ? pf_draw_cur - pf_wait_cur : 0;
    (void)core;
    pf_run_s += pf_run_cur; pf_vcb_s += pf_vcb_cur; pf_hash_s += pf_hash_cur;
    pf_draw_s += draw; pf_wait_s += pf_wait_cur; pf_pump_s += pf_pump_cur; pf_net_s += pf_net_cur;
    pf_work_s += work;
    if (work > pf_max) pf_max = work;
    if (work > 16700ULL) pf_slow++;
    pf_n++;
    pf_cur_reset();
    if (!pf_t0) pf_t0 = tf0;
    if (tf1 - pf_t0 >= 2000000ULL && pf_n > 0) {
        unsigned long long n = pf_n, el = tf1 - pf_t0;
        unsigned long long a_run = pf_run_s / n, a_vcb = pf_vcb_s / n, a_hash = pf_hash_s / n;
        unsigned long long a_core = a_run > a_vcb + a_hash ? a_run - a_vcb - a_hash : 0;
        unsigned long long a_draw = pf_draw_s / n, a_pump = pf_pump_s / n, a_wait = pf_wait_s / n, a_net = pf_net_s / n;
        unsigned long long a_work = pf_work_s / n;
        logf_("rend: fps=%u trabajo=%u.%02u [nucleo=%u.%02u video=%u.%02u hash=%u.%02u dibujo=%u.%02u audio=%u.%02u] red=%u.%02u espera=%u.%02u max=%u.%02u lentos=%u/%u saltos=%u",
              (unsigned)((n * 1000000ULL + el / 2) / el),
              PF_MS(a_work), PF_MS(a_core), PF_MS(a_vcb), PF_MS(a_hash), PF_MS(a_draw), PF_MS(a_pump),
              PF_MS(a_net), PF_MS(a_wait), PF_MS(pf_max), pf_slow, (unsigned)n, pf_skip);
        pf_window_reset();
    }
}

static uint32_t crc32_buf(const uint8_t *d, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    size_t i;
    int k;
    for (i = 0; i < n; i++) {
        c ^= d[i];
        for (k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

static uint32_t fnv_u32(uint32_t h, uint32_t v)
{
    int i;
    for (i = 0; i < 4; i++) { h ^= (v >> (i * 8)) & 0xFF; h *= 16777619u; }
    return h;
}

static void pump(void);   /* atiende al sistema (boton PS, etc.) */

/* Latido: cada ~2 s escribe en megagenesis.log en que fase esta el programa. Si la consola se
 * cuelga, la ultima linea del log dice cuando y en que fase paso. */
static const char *g_stage = "inicio";
static uint32_t    g_hb;
static void heartbeat(void)
{
    if (++g_hb % 120 == 0) logf_("latido %u fase=%s", (unsigned)g_hb, g_stage);
}

/* ------------------------------------------------------------------ */
/* Configuracion (config.txt: clave=valor)                             */
/* ------------------------------------------------------------------ */
static void cfg_defaults(void)
{
    memset(&g_cfg, 0, sizeof g_cfg);
    g_cfg.port = DEFAULT_PORT;
    g_cfg.res = 720;                      /* v1.3: por defecto 720p (probado en la PS3) */
    g_cfg.audio = 1;                      /* v1.5: sonido activado por defecto (audio=off o R2 al abrir lo apaga) */
    g_cfg.render = 1;                     /* v1.3: por defecto dibujo por CPU, sin la GPU (la ruta GPU se colgo 3 veces) */
    g_cfg.upnp = 1;                       /* v1.6: abrir el puerto por UPnP (upnp=off en config.txt lo apaga) */
}

static void cfg_load(void)
{
    char path[300], line[300];
    FILE *f;
    cfg_defaults();
    snprintf(path, sizeof path, "%s/config.txt", g_dir);
    f = fopen(path, "r");
    if (!f) { logf_("sin config.txt (%s), uso valores por defecto", path); return; }
    while (fgets(line, sizeof line, f)) {
        char *k = line, *v, *e;
        while (*k == ' ' || *k == '\t') k++;
        if (*k == '#' || *k == ';' || *k == '\n' || *k == '\r' || !*k) continue;
        v = strchr(k, '=');
        if (!v) continue;
        *v++ = 0;
        e = k + strlen(k);
        while (e > k && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
        while (*v == ' ' || *v == '\t') v++;
        e = v + strlen(v);
        while (e > v && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
        if (!strcmp(k, "rom")) { /* v1.7: la ROM ya no se lee de aqui, se elige en el menu (carpeta roms) */ }
        else if (!strcmp(k, "mode"))      snprintf(g_cfg.mode, sizeof g_cfg.mode, "%s", v);
        else if (!strcmp(k, "code"))      snprintf(g_cfg.code, sizeof g_cfg.code, "%s", v);
        else if (!strcmp(k, "public_ip")) snprintf(g_cfg.public_ip, sizeof g_cfg.public_ip, "%s", v);
        else if (!strcmp(k, "delay"))     g_cfg.delay = atoi(v);
        else if (!strcmp(k, "port"))      g_cfg.port = atoi(v);
        else if (!strcmp(k, "res"))       { if (!strcmp(v, "auto")) g_cfg.res = 0; else if (!strcmp(v, "720")) g_cfg.res = 720; }
        else if (!strcmp(k, "render"))    { if (!strcmp(v, "gpu")) g_cfg.render = 0; else if (!strcmp(v, "cpu")) g_cfg.render = 1; }
        else if (!strcmp(k, "zoom"))      g_cfg.zoom = atoi(v);
        else if (!strcmp(k, "audio"))     { if (!strcmp(v, "off")) g_cfg.audio = 0; else if (!strcmp(v, "on")) g_cfg.audio = 1; }
        else if (!strcmp(k, "upnp"))      { if (!strcmp(v, "off")) g_cfg.upnp = 0; else if (!strcmp(v, "on")) g_cfg.upnp = 1; }
    }
    fclose(f);
    if (g_cfg.port <= 0 || g_cfg.port > 65535) g_cfg.port = DEFAULT_PORT;
}

/* ------------------------------------------------------------------ */
/* Fuente 5x7 (ASCII 32..90) y dibujo de texto en el lienzo            */
/* ------------------------------------------------------------------ */
static const uint8_t font5x7[59][5] = {
    {0x00,0x00,0x00,0x00,0x00},{0x00,0x00,0x5F,0x00,0x00},{0x00,0x07,0x00,0x07,0x00},
    {0x14,0x7F,0x14,0x7F,0x14},{0x24,0x2A,0x7F,0x2A,0x12},{0x23,0x13,0x08,0x64,0x62},
    {0x36,0x49,0x55,0x22,0x50},{0x00,0x05,0x03,0x00,0x00},{0x00,0x1C,0x22,0x41,0x00},
    {0x00,0x41,0x22,0x1C,0x00},{0x14,0x08,0x3E,0x08,0x14},{0x08,0x08,0x3E,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00},{0x08,0x08,0x08,0x08,0x08},{0x00,0x60,0x60,0x00,0x00},
    {0x20,0x10,0x08,0x04,0x02},
    {0x3E,0x51,0x49,0x45,0x3E},{0x00,0x42,0x7F,0x40,0x00},{0x42,0x61,0x51,0x49,0x46},
    {0x21,0x41,0x45,0x4B,0x31},{0x18,0x14,0x12,0x7F,0x10},{0x27,0x45,0x45,0x45,0x39},
    {0x3C,0x4A,0x49,0x49,0x30},{0x01,0x71,0x09,0x05,0x03},{0x36,0x49,0x49,0x49,0x36},
    {0x06,0x49,0x49,0x29,0x1E},
    {0x00,0x36,0x36,0x00,0x00},{0x00,0x56,0x36,0x00,0x00},{0x08,0x14,0x22,0x41,0x00},
    {0x14,0x14,0x14,0x14,0x14},{0x00,0x41,0x22,0x14,0x08},{0x02,0x01,0x51,0x09,0x06},
    {0x32,0x49,0x79,0x41,0x3E},
    {0x7E,0x11,0x11,0x11,0x7E},{0x7F,0x49,0x49,0x49,0x36},{0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x22,0x1C},{0x7F,0x49,0x49,0x49,0x41},{0x7F,0x09,0x09,0x09,0x01},
    {0x3E,0x41,0x49,0x49,0x7A},{0x7F,0x08,0x08,0x08,0x7F},{0x00,0x41,0x7F,0x41,0x00},
    {0x20,0x40,0x41,0x3F,0x01},{0x7F,0x08,0x14,0x22,0x41},{0x7F,0x40,0x40,0x40,0x40},
    {0x7F,0x02,0x0C,0x02,0x7F},{0x7F,0x04,0x08,0x10,0x7F},{0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06},{0x3E,0x41,0x51,0x21,0x5E},{0x7F,0x09,0x19,0x29,0x46},
    {0x46,0x49,0x49,0x49,0x31},{0x01,0x01,0x7F,0x01,0x01},{0x3F,0x40,0x40,0x40,0x3F},
    {0x1F,0x20,0x40,0x20,0x1F},{0x3F,0x40,0x38,0x40,0x3F},{0x63,0x14,0x08,0x14,0x63},
    {0x07,0x08,0x70,0x08,0x07},{0x61,0x51,0x49,0x45,0x43}
};

static void ui_text(int x, int y, const char *s, int sc, uint32_t col)
{
    for (; *s; s++, x += 6 * sc) {
        int c = (unsigned char)*s, cx, cy, i, j;
        if (c >= 'a' && c <= 'z') c -= 32;
        if (c == '_') c = '-';                /* v1.7: la fuente no trae _ ni [ ]: nombres de ROM mas legibles */
        else if (c == '[') c = '(';
        else if (c == ']') c = ')';
        if (c < 32 || c > 90) c = '?';
        for (cx = 0; cx < 5; cx++) {
            uint8_t colbits = font5x7[c - 32][cx];
            for (cy = 0; cy < 7; cy++) {
                if (!(colbits & (1 << cy))) continue;
                for (j = 0; j < sc; j++)
                    for (i = 0; i < sc; i++) {
                        int px = x + cx * sc + i, py = y + cy * sc + j;
                        if (px >= 0 && px < SCR_W && py >= 0 && py < SCR_H)
                            g_fb[py * SCR_W + px] = col;
                    }
            }
        }
    }
}

static void ui_center(int y, const char *s, int sc, uint32_t col)
{
    int w = (int)strlen(s) * 6 * sc - sc;
    ui_text((SCR_W - w) / 2, y, s, sc, col);
}

static void ui_clear(void)
{
    int i;
    for (i = 0; i < SCR_W * SCR_H; i++) g_fb[i] = 0xFF101838;
}

/* ------------------------------------------------------------------ */
/* v0.3.0: capa de menus a 1280x720 (solo dibujo; no toca la red ni el juego)                                       */
/* Los menus se dibujan en g_hr (1280x720, ARGB) con fuentes ya rasterizadas (Orbitron y Montserrat, embebidas en     */
/* base64) y un fondo de cielo/aurora. present() muestra g_hr en lugar del lienzo 256x240 cuando g_hr_on = 1.        */
/* Solo con render=cpu y pantalla de 640x360 o mas (hr_usable); si no, los menus se dibujan como en la v0.2.9.        */
/* ------------------------------------------------------------------ */

#define HR_W 1280
#define HR_H 720
static uint32_t g_hr[HR_W * HR_H];        /* lo que se esta dibujando */
static uint32_t g_hr_sky[HR_W * HR_H];    /* fondo (cielo, aurora, estrellas, montanas), se arma una sola vez */
static uint32_t g_hr_alt[HR_W * HR_H];    /* fondo del menu en partida: juego atenuado sobre el cielo */
static int      g_hr_on;                  /* 1 = el proximo present() muestra g_hr */
static int      g_hr_ready, g_hr_fail;

#define HC_SIL   0xFFCDD6EEu
#define HC_CY    0xFF64B4FFu
#define HC_DIM   0xFF96A5D7u
#define HC_LINE  0xFF5870C0u
#define HC_CARD  0xFF0A0E2Cu
#define HC_SEL   0xFF0C2056u
#define HC_WHITE 0xFFFFFFFFu
#define HC_TXT   0xFFE1E8FAu
#define HC_WARN  0xFFFFC040u
#define HC_BX    0xFF286EDCu
#define HC_BO    0xFFD23246u
#define HC_LOCK  0xFF505068u
#define HC_LOCKS 0xFFA0A0B0u
#define HC_EMPTY 0xFF1E285Au

enum { HF_LOGO, HF_H1, HF_CODE, HF_OB15, HF_OB17, HF_OB19, HF_OM13, HF_OM14, HF_OM16, HF_OM18, HF_BTN,
       HF_MS13, HF_MS14, HF_MS15, HF_MS17, HF_MS17B, HF_MS18, HF_COUNT };

typedef struct { uint16_t cp; uint8_t adv; int8_t xo, yo; uint8_t w, h; uint32_t off; } HrGlyph;
typedef struct { int mid, asc, n; HrGlyph *g; const uint8_t *bm; size_t bmlen; } HrFace;
static HrFace  g_hf[HF_COUNT];
static uint8_t *g_hf_blob;

/* ---- datos embebidos (generados con Pillow a partir de Orbitron y Montserrat; 4 bits de transparencia por pixel) ---- */
static const char *const hr_faces_b64[] = {
"EQwmDQAIIgAAUwApANwpJAAAAABJAAsA3Ask4gIAAEwAJwDcJySoAwAAVgAyANwyJGYGAABFACYA3CYk6gkAAFIAKQDcKSSWDAAASwAoANwoJHgPAABZACgA3CokSBIAACAAEAAAEAA8FQAATQA0ANw0JDwVAABO",
"ACoA3Cok5BgAAEEALgDcLiTYGwAARwAqANwqJBQfAAAAAAAo3///////////////2CAAAAAAAH///////////////////4AAAAAAj////////////////////5AAAABP/////////////////////1AAAA3/////",
"/////////////////gAAAv//////////////////////8wAAX///////////////////////cAAH///////////////////////4AAB/////QAAAAAAAAAAAAE////+AAAf////0AAAAAAAAAAAABP////gAAH//",
"//9AAAAAAAAAAAAAT////4AAB/////QAAAAAAAAAAAAAAAAAAAAAf////0AAAAAAAAAAAAAAAAAAAAAH////9AAAAAAAAAAAAAAAAAAAAAB////////////////////ZIAAAAAX/////////////////////gAAA",
"AC//////////////////////oAAAAN//////////////////////YAAABf/////////////////////+AAAACf/////////////////////0AAAAB/////////////////////9wAAAAAp3/////////////////",
"//gAAAAAAAAAAAAAAAAAAAAAT////4AAAAAAAAAAAAAAAAAAAAAE////+AAAAAAAAAAAAAAAAAAAAABP////gAAH////9AAAAAAAAAAAAAT////4AAB/////QAAAAAAAAAAAAE////+AAAf////0AAAAAAAAAAAA",
"BP////gAAH///////////////////////4AABf//////////////////////9wAAL///////////////////////QAAAz//////////////////////gAAAE//////////////////////YAAAAI////////////",
"////////+gAAAAAH///////////////////4AAAAAAACnf///////////////ZIAAAAAL////6AC////+gAv////oAL////6AC////+gAv////oAL////6AC////+gAv////oAL////6AC////+gAv////oAL///",
"/6AC////+gAv////oAL////6AC////+gAv////oAL////6AC////+gAv////oAL////6AC////+gAv////oAL////6AC////+gAv////oAL////6AC////+gAv////oAL////6AC////+gAv////oAL////6AC//",
"//+gAv////oAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAA",
"AAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAA",
"AAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAA",
"L////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL///",
"/5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL////5AAAAAAAAAAAAAAAAAAAAL///////////////////////0AL///////////////////////0AL///////",
"////////////////0AL///////////////////////0AL///////////////////////0AL///////////////////////0AL///////////////////////0AL///////////////////////0A7/////EAAAAA",
"AAAAAAAAAAAAAF/////5AG/////5AAAAAAAAAAAAAAAAAADv////8QAM/////zAAAAAAAAAAAAAAAAAH/////3AAA//////AAAAAAAAAAAAAAAAAH/////0AAACv////9QAAAAAAAAAAAAAAAK/////0AAAAH///",
"//4AAAAAAAAAAAAAAAP/////sAAAAAf/////gAAAAAAAAAAAAAAM/////yAAAAAA7/////EAAAAAAAAAAAAAb/////gAAAAAAF/////6AAAAAAAAAAAAAO/////hAAAAAAAL/////zAAAAAAAAAAAAj/////YAAA",
"AAAAAv/////AAAAAAAAAAAAv/////AAAAAAAAACf////9gAAAAAAAAAAv/////MAAAAAAAAAHv////4AAAAAAAAABP////+gAAAAAAAAAAb/////gAAAAAAAAA3/////EAAAAAAAAAAA3/////IAAAAAAABv////",
"+AAAAAAAAAAAAE/////7AAAAAAAB7////+AAAAAAAAAAAAAL/////0AAAAAACf////9QAAAAAAAAAAAAAv/////QAAAAAC/////8AAAAAAAAAAAAAACP////9gAAAAC/////8wAAAAAAAAAAAAAADv////4QAAAF",
"/////5AAAAAAAAAAAAAAAAb/////kAAADf////8QAAAAAAAAAAAAAAAAz/////IAAH/////3AAAAAAAAAAAAAAAAAD/////7AAH/////0AAAAAAAAAAAAAAAAAAK/////0AK/////0AAAAAAAAAAAAAAAAAAAf//",
"///QP/////sAAAAAAAAAAAAAAAAAAAB/////98/////yAAAAAAAAAAAAAAAAAAAADf//////////gAAAAAAAAAAAAAAAAAAAAAX//////////gAAAAAAAAAAAAAAAAAAAAAAv/////////YAAAAAAAAAAAAAAAAA",
"AAAAAC/////////AAAAAAAAAAAAAAAAAAAAAAAAJ////////MAAAAAAAAAAAAAAAAAAAAAAAAe//////+gAAAAAAAAAAAAAAAAAAAAAAAABv//////EAAAAAAAAAAAAAAAAAAAAAAAAADf////9wAAAAAAAAAAAA",
"AAAAAAAAAAAAAAT////+AAAAAAAAAAAAAAAAAAAAAAAAAAAAv///9QAAAAAAAAAAAAAAH/////////////////////8gAB//////////////////////IAAf/////////////////////yAAH///////////////",
"//////8gAB//////////////////////IAAf/////////////////////yAAH/////////////////////8gAB//////////////////////IAAf////wAAAAAAAAAAAAAAAAAAAH////8AAAAAAAAAAAAAAAAAA",
"AB/////AAAAAAAAAAAAAAAAAAAAf////wAAAAAAAAAAAAAAAAAAAH////8AAAAAAAAAAAAAAAAAAAB/////AAAAAAAAAAAAAAAAAAAAf//////////////////MAAAAAH//////////////////zAAAAAB//////",
"////////////8wAAAAAf//////////////////MAAAAAH//////////////////zAAAAAB//////////////////8wAAAAAf//////////////////MAAAAAH//////////////////zAAAAAB/////AAAAAAAAA",
"AAAAAAAAAAAf////wAAAAAAAAAAAAAAAAAAAH////8AAAAAAAAAAAAAAAAAAAB/////AAAAAAAAAAAAAAAAAAAAf////wAAAAAAAAAAAAAAAAAAAH////8AAAAAAAAAAAAAAAAAAAB//////////////////////",
"IAAf/////////////////////yAAH/////////////////////8gAB//////////////////////IAAf/////////////////////yAAH/////////////////////8gAB//////////////////////IAAf////",
"/////////////////yAAT///////////////////6jAAAAAE/////////////////////6AAAABP/////////////////////8AAAAT//////////////////////4AAAE///////////////////////xAABP//",
"////////////////////9wAAT///////////////////////oAAE///////////////////////7AABP////gAAAAAAAAAAAAB/////AAAT////4AAAAAAAAAAAAAf////wAAE////+AAAAAAAAAAAAAH////8AA",
"BP////gAAAAAAAAAAAAB/////AAAT////4AAAAAAAAAAAAAf////wAAE////+AAAAAAAAAAAAAH////8AABP////gAAAAAAAAAAAAB/////AAAT////4AAAAAAAAAAAAAf////wAAE//////////////////////",
"/7AABP//////////////////////+gAAT///////////////////////cAAE///////////////////////xAABP//////////////////////kAAAT//////////////////////AAAAE//////////////////",
"///6AAAABP///////////////////qQAAAAAT////4AAAAAAC//////2AAAAAAAE////+AAAAAAAHf/////0AAAAAABP////gAAAAAAAL//////iAAAAAAT////4AAAAAAAAT//////QAAAAAE////+AAAAAAAAA",
"f/////+wAAAABP////gAAAAAAAAAn/////+QAAAAT////4AAAAAAAAAAz/////9gAAAE////+AAAAAAAAAAB7/////9AAABP////gAAAAAAAAAAD//////4gAAT////4AAAAAAAAAAAF//////sAAE////+AAAAA",
"AAAAAAAH/////8AABP////gAAAAAAAAAAAAK/////AAAL////6AAAAAAAAAAAB3////5AAAv////oAAAAAAAAAAAv/////kAAC////+gAAAAAAAAAAn/////+AAAL////6AAAAAAAAAAf//////RAAAv////oAAA",
"AAAAAAT//////iAAAC////+gAAAAAAAAL//////0AAAAL////6AAAAAAAAHf/////2AAAAAv////oAAAAAAADP/////5AAAAAC////+gAAAAAACv/////7AAAAAAL////6AAAAAAB//////9AAAAAAAv////oAAA",
"AABf/////+IAAAAAAC////+gAAAAA///////MAAAAAAAL////6AAAAAe//////UAAAAAAAAv////oAAAAN//////gAAAAAAAAC////////////////oAAAAAAAAAL///////////////wAAAAAAAAAAv////////",
"//////4QAAAAAAAAAC//////////////8wAAAAAAAAAAL//////////////zAAAAAAAAAAAv//////////////4QAAAAAAAAAC///////////////8AAAAAAAAAAL///////////////+gAAAAAAAAAv////oAAA",
"AN//////gAAAAAAAAC////+gAAAAHv/////1AAAAAAAAL////6AAAAAD//////8wAAAAAAAv////oAAAAABf/////+EAAAAAAC////+gAAAAAAj//////QAAAAAAL////6AAAAAAAK//////sAAAAAAv////oAAA",
"AAAADP/////4AAAAAC////+gAAAAAAAB7/////9gAAAAL////6AAAAAAAAAv//////QAAAAv////oAAAAAAAAAT//////iAAAC////+gAAAAAAAAAH//////0QAAL////6AAAAAAAAAACf/////4AAAv////oAAA",
"AAAAAAAAv/////kAAC////+gAAAAAAAAAAAd////+QAM/////3AAAAAAAAAAAAAAv/////oB7/////QAAAAAAAAAAAAI/////9AAX/////4gAAAAAAAAAABf/////yAACf/////QAAAAAAAAAAL/////9gAAAN//",
"///6AAAAAAAAAA3/////oAAAAC//////cAAAAAAAAK/////9AAAAAAb/////9AAAAAAAB//////zAAAAAACv/////iAAAAAAT/////9wAAAAAAAe/////9AAAAAC7/////sAAAAAAAAD//////oAAAAN/////+EA",
"AAAAAAAAf/////9wAACv/////zAAAAAAAAAAC//////0AAf/////9wAAAAAAAAAAAe/////+EE//////sAAAAAAAAAAAAE//////wu/////+EAAAAAAAAAAAAAf////////////0AAAAAAAAAAAAAAC/////////",
"//+AAAAAAAAAAAAAAAAe//////////wAAAAAAAAAAAAAAAAE/////////+IAAAAAAAAAAAAAAAAAj////////1AAAAAAAAAAAAAAAAAADP//////+QAAAAAAAAAAAAAAAAAAAe//////0AAAAAAAAAAAAAAAAAAA",
"AE//////IAAAAAAAAAAAAAAAAAAAAAn////2AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAA",
"AAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAA",
"AAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAAAAAAAAAAAAAj////0AAAAAAAAAAD//////////+9QAAAAAAAAAu7/////////////////////77AAAAAAAAAH/v//////////",
"///////////+4gAAAAAAAAz+//////////////////////72AAAAAAAAPu///////////////////////vsAAAAAAACP7///////////////////////7jAAAAAAAN/v///////////////////////vgAAAAAAE",
"/v///////////////////////+/AAAAAAAn+/////////////////////////vQAAAAAHv7/////////////////7//////+6QAAAABf7//////+//////////7+//////79AAAAAK/v/////+/////////+/Y/v",
"/////+9QAAAC7u/////+/N/v//////79C/7/////76AAAAb+/////+7i3+///////v4D/v/////v4QAAC/7/////72Dv7//////+/hCP7/////71AAAu7/////78Ae/v//////7+EAzu/////vsAAI/v////7uIB",
"7+///////v4QBP7/////7iAAz+/////vcAHv7//////+/hAAr+/////vcAPu/////vwAAe/v//////7+EAAd7v///+/ACf7////+4wAB7+///////v4QAAX+/////uMN/v///++QAAHv7//////+/hAAAL/v///+",
"9z/v///+7RAAAe/v//////7+EAAALu7///78v+////71AAAB7+///////v4QAAAH/v//////////76AAAAHv7//////+/hAAAADP7/////////7uIAAAAe/v//////7+EAAAAC7u/////////vYAAAAB7+//////",
"/v4QAAAACP7////////vwAAAAAHv7//////+/hAAAAAAz+///////u4gAAAAAe/v//////7+EAAAAAA+7//////+9wAAAAAB7+///////v4QAAAAAAn+/////+/AAAAAAAHv7//////+/hAAAAAAAd7v////70AA",
"AAAAAe/v//////7+EAAAAAAAX+7u7u74AAAAAAAB7+///////v4QAAAAAAAK/////9EAAAAAAAHv7//////+/hAAAAAAAAKru7u7QAAAAAAAAe/v//////7+EAAAAAAAAAAAAAAAAAAAAAAB7+///////v4QAAAA",
"AAAAAAAAAAAAAAAAAAHv7//////+/hAAAAAAAAAAAAAAAAAAAAAAAe/v//////////////73AAAAAAAAAe/v//////////////7uIAAAAAAAAe/v///////////////vwAAAAAAAAe/v///////////////+9wAA",
"AAAAAe/v///////////////+7iAAAAAAAe/v////////////////78AAAAAAAe/v/////////////////vcAAAAAAe/v/////////////////u4gAAAAAe/v/////////////////+/AAAAAAe/v////////////",
"//////73AAAAAe/v//////////////////7uIAAAAe/v////////7//////////vwAAAAe/v///////////////////+9wAAAe/v///////+7u/////////+7iAAAe/v//////79f+//////////78AAAe/v////",
"//7+Cv7//////////vcAAe/v//////7+Ae7v/////////u4gAe/v//////7+EG/v/////////+/AAe/v//////7+EAv+//////////73Ae/v//////7+EALu7/////////7uIO/v//////7+EABv7//////////v",
"sN/v//////7+EAAL/v/////////++N/v//////7+EAAC7u//////////7+////////7+EAAAb+///////////v////////7+EAAAC/7///////////////////7+EAAAAu7v//////////////////7+EAAAAG/v",
"//////////////////7+EAAAAAv+//////////////////7+EAAAAALu7/////////////////7+EAAAAABv7/////////////////7+EAAAAAAL/v////////////////7+EAAAAAAC7u////////////////7+",
"EAAAAAAAb+////////////////7+EAAAAAAAC/7///////////////7+EAAAAAAAAu7v//////////////7+EAAAAAAAAG/v//////////8AAAAAAAAALu////////71AAAAAAAAAAAAAAAAAACP7////////vsA",
"AAAAAAAAAAAAAAAAAd7v////////7jAAAAAAAAAAAAAAAAAF/v/////////vkAAAAAAAAAAAAAAAAAvu/////////+7hAAAAAAAAAAAAAAAAPu///////////vcAAAAAAAAAAAAAAACf7//////////+/QAAAAAA",
"AAAAAAAAAe7v/+7u7u7u7//vQAAAAAAAAAAAAAAH/v///////////++wAAAAAAAAAAAAAA3+//5TMzMzNN/v/uIAAAAAAAAAAAAAT+/++wAAAAAAj+/++AAAAAAAAAAAAAC/7/72AAAAAAA+7/7tEAAAAAAAAAAA",
"Au7//uIAAAAAAAz+/+9QAAAAAAAAAAAI/v/vsAAAAAAACP7/7rAAAAAAAAAAAB3u/+9gAAAAAAAD7v/+4wAAAAAAAAAAX+//7iAAAAAAAADP7/75AAAAAAAAAAC+7/77AAAAAAAAAH/v/u4QAAAAAAAAA+7//vcB",
"ARERERERTu//73AAAAAAAAAJ/v///u7u7u7u7u7e///v0AAAAAAAAB7u//////////////////70AAAAAAAAf+////7u7u7u7u7u7////vsAAAAAAADf7///////////////////7iAAAAAABP7/////////////",
"///+///vgAAAAAAL/v//7u7u7u7u7u7u7v///+7RAAAAAC7v////////////////7f7//vUAAAAAj+//78zu7u7u7u7u7t7J/v/+6wAAAAHe7//vYBARERERERERAQPu///uMAAABf7//+4gAAAAAAAAAAAAAM/v",
"/++QAAAL7v/++wAAAAAAAAAAAAAAj+//7uEAAD7v//72AAAAAAAAAAAAAAA+7//+9wAAn+///uIAAAAAAAAAAAAAAAz+//79AAHu7//vsAAAAAAAAAAAAAAACP7//+9AB/7//+9gAAAAAAAAAAAAAAAD7v//7qAM",
"/v//7iAAAAAAAAAAAAAAAADP7//+4k/v//77AAAAAAAAAAAAAAAAAI/v//74vu///vYAAAAAAAAAAAAAAAAAPu///v4AAASc7////////////////slAAAAAAa/////////////////////6EAAAPf7u////////",
"/////////+7v0wAB3+/////////////////////+/RAK/v//////////////////////76BP7////+7u7u7u7u7u7u7u/////vSv7////v//////////////7////vrP7////+7u7u7u7u7u7u7u/////vz////+",
"5xERERERERERERERfu/////////vcAAAAAAAAAAAAAAAB/7///////7uEAAAAAAAAAAAAAAAAe7v//////79AAAAAAAAAAAAAAAAAN7u7u7///7+EAAAAAAAAAAAAAAAAe////////7+EAAAAAAAAAAAAAAAAM3d",
"3d3///7+EAAAAAAAABARERERERERERH///7+EAAAAAAADe7u7u7u7t3d3d3///7+EAAAAAAAHv////////////////7+EAAAAAAAHe7u7u7u7u7u7u7///7+EAAAAAAAHv7///////////////7+EAAAAAAAHv7/",
"//////////////7+EAAAAAAAHe7u7u7u7v////////7+EAAAAAAAHv////////////////7+EAAAAAAADe7u7u7u7u////////7+EAAAAAAAABAREREREe/v//////79AAAAAAAAAAAAAAAAAN/v//////7uEAAA",
"AAAAAAAAAAAAAe7v///////vcAAAAAAAAAAAAAAAB/7////////+5xERERERERERERERfu/////P7////+7u7u7u7u7u7u7u/////vyv7////v//////////////7////vpP7////+7u7u7u7u7u7u7u/////vQK",
"/v//////////////////////76AB3+/////////////////////+/RAAPf7u/////////////////+7v0wAAAa/////////////////////6EAAAAASc7////////////////slAAAAIGjYA1T8AAEEAHADnHBkA",
"AAAAQgAcAOccGV4BAABDABwA5xwZvAIAAEQAHADnHBkaBAAARQAaAOcaGXgFAABGABkA5xkZvQYAAEcAHADnHBn2BwAASAAdAOcdGVQJAABJAAcA5wgZvwoAAEoAGwDnGxkjCwAASwAbAOcbGXUMAABMABoA5xsZ",
"xw0AAE0AIADnIBkZDwAATgAcAOccGakQAABPABwA5xwZBxIAAFAAGwDnGxllEwAAUQAeAOceGbcUAABSABwA5xwZLhYAAFMAHADnHBmMFwAAVAAaAOcaGeoYAABVABwA5xwZLxoAAFYAIgDnIhmNGwAAVwAoAOco",
"GTYdAABYABwA5xwZKh8AAFkAGwDnHRmIIAAAWgAcAOccGfMhAAAwABwA5xwZUSMAADEADQDnDhmvJAAAMgAcAOccGV4lAAAzABwA5xwZvCYAADQAGQDnGRkaKAAANQAcAOccGVMpAAA2ABwA5xwZsSoAADcAFgDn",
"FhkPLAAAOAAcAOccGSItAAA5ABwA5xwZgC4AACAACwAACwDeLwAALwASAOcSGd4vAAAtABIA8xINvzAAAC4ACAD7CAU0MQAAOgAIAOwIFEgxAAAsAAgA+wgKmDEAACEABwDnCBnAMQAAPwAXAOcXGSQyAAAoAAoA",
"5woZRDMAACkACgDnChnBMwAAJQAhAOchGT40AAArAA8A7w8R2zUAAMEAHADfHCFbNgAAyQAaAN8aISk4AADNAAcA3wkh1jkAANMAHADfHCFrOgAA2gAcAN8cITk8AADRABwA3xwhBz4AAAAAS///////////2AAA",
"AAj/////////////0QAAT//////////////7AADP//////////////8gAP///////////////2AA///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAADv//cAD///MAAAAA",
"AAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAADv//cAD///////////////9wAP///////////////3AA////////////////cAD///////////////9wAP///////////////3AA///zAAAAAAAADv//cAD/",
"//MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP////////////2BAAAA////////////",
"//0gAAD//////////////8AAAP//////////////9AAA///////////////3AAD///QAAAAAAADP//gAAP//9AAAAAAAAM//+AAA///0AAAAAAAAz//4AAD///QAAAAAAADP//gAAP//9AAAAAAAAM//+AAA////",
"///////////3AAD///////////////YAAP///////////////QAA////////////////QAD///////////////9wAP//9AAAAAAAAA3//3AA///0AAAAAAAADf//cAD///QAAAAAAAAN//9wAP//9AAAAAAAAA3/",
"/3AA///0AAAAAAAADf//cAD///////////////9gAP///////////////zAA///////////////7AAD//////////////9EAAP/////////////YAAAAAFz/////////////UAAJ//////////////9QAF//////",
"/////////1AA3///////////////UAD///////////////9QAf//8gAAAAAAAAAAAAAB///yAAAAAAAAAAAAAAH///IAAAAAAAAAAAAAAf//8gAAAAAAAAAAAAAB///yAAAAAAAAAAAAAAH///IAAAAAAAAAAAAA",
"Af//8gAAAAAAAAAAAAAB///yAAAAAAAAAAAAAAH///IAAAAAAAAAAAAAAf//8gAAAAAAAAAAAAAB///yAAAAAAAAAAAAAAH///IAAAAAAAAAAAAAAf//8gAAAAAAAAAAAAAB///yAAAAAAAAAAAAAAH///IAAAAA",
"AAAAAAAAAP///////////////1AA3///////////////UABf//////////////9QAAn//////////////1AAAFz/////////////UAD/////////////2AAAAP//////////////0QAA///////////////7AAD/",
"//////////////8gAP///////////////2AA///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAA",
"Dv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA////",
"////////////YAD///////////////8gAP//////////////+wAA///////////////RAAD/////////////2AAAAP//////////////kAD//////////////5AA//////////////+QAP//////////////kAD/",
"/////////////5AA///1AAAAAAAAAAAAAP//9QAAAAAAAAAAAAD///UAAAAAAAAAAAAA///1AAAAAAAAAAAAAP//9QAAAAAAAAAAAAD////////////zAAAA////////////8wAAAP////////////MAAAD/////",
"///////zAAAA////////////8wAAAP//9QAAAAAAAAAAAAD///UAAAAAAAAAAAAA///1AAAAAAAAAAAAAP//9QAAAAAAAAAAAAD///UAAAAAAAAAAAAA//////////////+QAP//////////////kAD/////////",
"/////5AA//////////////+QAP//////////////kAD//////////////5AP//////////////kA//////////////+QD//////////////5AP//////////////kA///1AAAAAAAAAAAAD///UAAAAAAAAAAAAP",
"//9QAAAAAAAAAAAA///1AAAAAAAAAAAAD///UAAAAAAAAAAAAP////////////MAAA////////////8wAAD////////////zAAAP////////////MAAA////////////8wAAD///UAAAAAAAAAAAAP//9QAAAAAA",
"AAAAAA///1AAAAAAAAAAAAD///UAAAAAAAAAAAAP//9QAAAAAAAAAAAA///1AAAAAAAAAAAAD///UAAAAAAAAAAAAP//9QAAAAAAAAAAAA///1AAAAAAAAAAAAD///UAAAAAAAAAAAAAAFz//////////9gAAAAJ",
"/////////////9EAAF//////////////+wAA3///////////////IAD///////////////9QAf//8gAAAAAAAA///2AB///yAAAAAAAAD///YAH///IAAAAAAAAAAAAAAf//8gAAAAAAAAAAAAAB///yAAAAAAAA",
"AAAAAAH///IAAAAAAAAAAAAAAf//8gAAAAT//////2AB///yAAAABP//////YAH///IAAAAE//////9gAf//8gAAAAT//////2AB///yAAAABP//////YAH///IAAAAAAAAP//9gAf//8gAAAAAAAA///2AB///y",
"AAAAAAAAD///YAH///IAAAAAAAAP//9gAP///////////////1AA3///////////////IABf//////////////sAAAn/////////////0QAAAFz//////////9gAAAH///MAAAAAAAAF///gAB///zAAAAAAAABf",
"//4AAf//8wAAAAAAAAX//+AAH///MAAAAAAAAF///gAB///zAAAAAAAABf//4AAf//8wAAAAAAAAX//+AAH///MAAAAAAAAF///gAB///zAAAAAAAABf//4AAf//8wAAAAAAAAX//+AAH///MAAAAAAAAF///gAB",
"////////////////4AAf///////////////+AAH////////////////gAB////////////////4AAf///////////////+AAH///MAAAAAAAAF///gAB///zAAAAAAAABf//4AAf//8wAAAAAAAAX//+AAH///MA",
"AAAAAAAF///gAB///zAAAAAAAABf//4AAf//8wAAAAAAAAX//+AAH///MAAAAAAAAF///gAB///zAAAAAAAABf//4AAf//8wAAAAAAAAX//+AAH///MAAAAAAAAF///gAAH///MB///zAf//8wH///MB///zAf//",
"8wH///MB///zAf//8wH///MB///zAf//8wH///MB///zAf//8wH///MB///zAf//8wH///MB///zAf//8wH///MB///zAf//8wH///MAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAA",
"AAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAA",
"AAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QAAAAAAAAAAAAAL//+QDf//YAAAAAAAAL//+QDf//YAAAAAAAAL//+QDf//YAAAAAAAAL//+QDf//////////////+A",
"Cv//////////////9QA///////////////0AAH/////////////+IAAAO+//////////6RAAAAH///MAAAAAAAX///kAH///MAAAAAAC////gAH///MAAAAAAd///+IAH///MAAAAAC////zAAH///MAAAAAj///",
"9gAAH///MAAAAF////kAAAH///MAAAAv///7AAAAH///MAAAHf///RAAAAH///MAAAv///8gAAAAH///MAAI////QAAAAAH//////////3AAAAAAH/////////+gAAAAAAH/////////8QAAAAAAH/////////+g",
"AAAAAAH//////////3AAAAAAH///MAAJ////QAAAAAH///MAAAv///8gAAAAH///MAAAHv///RAAAAH///MAAAA////7AAAAH///MAAAAF////kAAAH///MAAAAAj///9gAAH///MAAAAAC////zAAH///MAAAAA",
"Ad///+IAH///MAAAAAAC////gAH///MAAAAAAAX///kAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAA",
"AAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8w",
"AAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAf///////////////2Af///////////////2Af///////////////2Af///////////////2Af//",
"/////////////2AB///7AAAAAAAAAAj///YAAf///5AAAAAAAABf///2AAH////3AAAAAAAD////9gAB/////0AAAAAAHv////YAAf/////yAAAAAM/////2AAH//////RAAAAr/////9gAB///////AAACP////",
"//YAAf//////+gAF///////2AAH///z///9wP////P//9gAB///zz///9u///+Hv//YAAf//8h3///////8w7//2AAH///IC///////1AO//9gAB///yAE//////gADv//YAAf//8gAG////+gAA7//2AAH///IA",
"AJ///8AAAO//9gAB///yAAAL//4QAADv//YAAf//8gAAAN/zAAAA7//2AAH///IAAAAeUAAAAO//9gAB///yAAAAAQAAAADv//YAAf//8gAAAAAAAAAA7//2AAH///IAAAAAAAAAAO//9gAB///yAAAAAAAAAADv",
"//YAAf//8gAAAAAAAAAA7//2AAH///IAAAAAAAAAAO//9gAB///yAAAAAAAAAADv//YAAf//+wAAAAAAAA///2AB////kAAAAAAAD///YAH////2AAAAAAAP//9gAf////8wAAAAAA///2AB/////+EAAAAAD///",
"YAH//////QAAAAAP//9gAf//////oAAAAA///2AB///////4AAAAD///YAH///z///9QAAAP//9gAf//88////MAAA///2AB///yHv///hAAD///YAH///ID////wAAP//9gAf//8gBf///5AA///2AB///yAAj/",
"//9wD///YAH///IAAL////QP//9gAf//8gAADf///i///2AB///yAAAC7///3///YAH///IAAABP//////9gAf//8gAAAAb//////2AB///yAAAAAJ//////YAH///IAAAAAC/////9gAf//8gAAAAAB3////2AB",
"///yAAAAAAAv////YAH///IAAAAAAAT///9gAf//8gAAAAAAAH///2AAAFz//////////9YAAAAK/////////////7AAAG//////////////+QAA7///////////////AAH///////////////9AAv//8QAAAAAA",
"AA///0AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//",
"8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9AAf///////////////0AA7///////////////AABv////////////",
"//kAAAr/////////////wAAAAGz//////////9cAAAH/////////////1wAAH//////////////8AAH///////////////kAH///////////////8QH///////////////9QH///IAAAAAAAAP//9gH///IAAAAA",
"AAAP//9gH///IAAAAAAAAP//9gH///IAAAAAAAAP//9gH///IAAAAAAAAP//9gH///IAAAAAAAAP//9gH///IAAAAAAAAP//9gH///////////////9AH///////////////8QH///////////////kAH///////",
"///////7AAH/////////////xwAAH///IAAAAAAAAAAAAAH///IAAAAAAAAAAAAAH///IAAAAAAAAAAAAAH///IAAAAAAAAAAAAAH///IAAAAAAAAAAAAAH///IAAAAAAAAAAAAAH///IAAAAAAAAAAAAAH///IA",
"AAAAAAAAAAAAAABc///////////WAAAAAAr/////////////sAAAAG//////////////+AAAAO///////////////wAAAf///////////////zAAAv//8QAAAAAAAA///0AAAv//8QAAAAAAAA///1AAAv//8QAA",
"AAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAA",
"AAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAAAAAAAA///1AAAv//8QAAAAAAAA///1AAAf/////////////////xAO/////////////////xAG/////////////////xAAr/////",
"///////////xAABs///////////////xAv/////////////XAAAC//////////////+wAAL///////////////gAAv///////////////wAC////////////////QAL///IAAAAAAAAP//9QAv//8gAAAAAAAA//",
"/1AC///yAAAAAAAAD///UAL///IAAAAAAAAP//9QAv//8gAAAAAAAA///1AC///yAAAAAAAAD///UAL///IAAAAAAAAP//9QAv///////////////0AC////////////////AAL///////////////gAAv//////",
"////////sAAC/////////////9cAAAL///IAAABv///3AAAAAv//8gAAAAn///9QAAAC///yAAAAAL////MAAAL///IAAAAADf///hAAAv//8gAAAAAC7///0AAC///yAAAAAAA////7AAL///IAAAAAAAX///9Q",
"Av//8gAAAAAAAI///1AAAH3//////////8YAAAAM/////////////7AAAI//////////////+QAA////////////////AAP///////////////8gBP//8AAAAAAAAC///zAE///wAAAAAAAAL///MAT///AAAAAA",
"AAAAAAAABP//8AAAAAAAAAAAAAAE///wAAAAAAAAAAAAAAP/////////////xgAAAP//////////////sAAAj//////////////4AAAM//////////////4AAAB9/////////////yAAAAAAAAAAAAAAL///MAAA",
"AAAAAAAAAAAv//8wAAAAAAAAAAAAAC///zAE///wAAAAAAAAL///MAT///AAAAAAAAAv//8wA////////////////yAB///////////////+AACv//////////////gAABz/////////////sAAAAH3/////////",
"/8YAAF////////////////Jf///////////////yX///////////////8l////////////////Jf///////////////yAAAAAAC///kAAAAAAAAAAAAAv//5AAAAAAAAAAAAAL//+QAAAAAAAAAAAAC///kAAAAA",
"AAAAAAAAv//5AAAAAAAAAAAAAL//+QAAAAAAAAAAAAC///kAAAAAAAAAAAAAv//5AAAAAAAAAAAAAL//+QAAAAAAAAAAAAC///kAAAAAAAAAAAAAv//5AAAAAAAAAAAAAL//+QAAAAAAAAAAAAC///kAAAAAAAAA",
"AAAAv//5AAAAAAAAAAAAAL//+QAAAAAAAAAAAAC///kAAAAAAAAAAAAAv//5AAAAAAAAAAAAAL//+QAAAAAAAAAAAAC///kAAAAAAAAAAAAAv//5AAAAAAAC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//",
"8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP",
"//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EA",
"AAAAAAAP//9AAf///////////////0AA7///////////////AABv//////////////kAAAr/////////////wAAAAGz//////////9cAAAj///kAAAAAAAAAAAAH///6AO///yAAAAAAAAAAAB7///EAb///sAAA",
"AAAAAAAAn///gAAN///0AAAAAAAAAAL///4AAAT///0AAAAAAAAAC///9gAAAL///2AAAAAAAABP///AAAAAL///4QAAAAAAAN///0AAAAAI///4AAAAAAAG///6AAAAAAHv//8gAAAAAA7///IAAAAAAG///6AA",
"AAAAj///gAAAAAAADf//8wAAAAL///4AAAAAAAAE///8AAAACv//9gAAAAAAAAC///9gAAA////QAAAAAAAAAC///+AAAM///0AAAAAAAAAACf//+AAF///7AAAAAAAAAAAB////EA7///IAAAAAAAAAAAB///+g",
"f///kAAAAAAAAAAAAA3///T///4QAAAAAAAAAAAABf//////9gAAAAAAAAAAAAAAv//////QAAAAAAAAAAAAAAA//////0AAAAAAAAAAAAAAAAn////7AAAAAAAAAAAAAAAAAf////IAAAAAAAAAAAAAAAAAf///",
"kAAAAAAAAAAAAAAAAAAO//8QAAAAAAAACv//8AAAAAAL//+AAAAAAC///3AE///1AAAAAB///+AAAAAAf///EADv//sAAAAAb///8wAAAADf//sAAJ///xAAAADP///5AAAAA///9gAAP///YAAAAv////4AAAAJ",
"///wAAAN///AAAAH/////1AAAA7//6AAAAf///IAAA3/////oAAAT///QAAAAv//9wAAP//////xAACv//4AAAAAz//9AACf//////YAAP//+QAAAABv//8wAO//++///AAF///zAAAAAB///5AE///1j///IAv/",
"/+AAAAAAC///4Ar///Av//9wH///gAAAAAAF///0D///kA3//9Bv//8gAAAAAAD///pf//9AB///88///QAAAAAAAK///8///gAB///7///3AAAAAAAAT//////4AAC///////EAAAAAAAAO//////IAAG//////",
"sAAAAAAAAAn/////0AAAD/////9gAAAAAAAAA/////9wAAAK/////xAAAAAAAAAA3////xAAAAT////6AAAAAAAAAACP///7AAAAAO////UAAAAAAAAAAC////YAAAAAn///4AAAAAAAAAAADP//8AAAAAA///+Q",
"AAAAAAAAAAAH//+gAAAAAA3//0AAAAAAAAAAAAH//1AAAAAACP/+AAAAAAAH///3AAAAAAAAz///AAb///9AAAAAAAr///8AAN////MAAAAAj///+AAALv///hAAAAX///+gAAAE////wAAAP////QAAAABv///6",
"AALv///hAAAAAAn///+ADf///zAAAAAAAM////a////2AAAAAAAAHv///////4AAAAAAAAAD///////7AAAAAAAAAABf/////9EAAAAAAAAAAAj////+IAAAAAAAAAAAAO////cAAAAAAAAAAAAI/////iAAAAAA",
"AAAAAF//////0QAAAAAAAAAD///////7AAAAAAAAAB7///////+QAAAAAAAAz///9c////YAAAAAAAn///9wHf///zAAAAAAf///+gAC7///4gAAAAT////AAABP///9AAAALv///RAAAAb///+wAADf///yAAAA",
"AI////gABv///0AAAAAAC////wAH///3AAAAAAAA3///AC////QAAAAAAAAD////MF///+IAAAAAAAHv//9wAK///9AAAAAAAM///7AAAN///6AAAAAAn///4QAAA////3AAAABf///0AAAAB////0AAAC////kA",
"AAAADP///hAAHf///QAAAAAALv///AAL////IAAAAAAAX///+gj///9gAAAAAAAAn///+v///6AAAAAAAAAA3///////4QAAAAAAAAAC///////zAAAAAAAAAAAG//////gAAAAAAAAAAAAK/////AAAAAAAAAAA",
"AAAe////EAAAAAAAAAAAAABP//9QAAAAAAAAAAAAAAH///MAAAAAAAAAAAAAAB///zAAAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAAH///MAAAAAAAAAAAAAAB///zAAAAAAAAAAAAAAAf//8wAAAAAAAAAAAAAAH/",
"//MAAAAAAAAAAAAAAB///zAAAAAAAAAAAAAAAf//8wAAAAAAAAT///////////////8wBP///////////////zAE////////////////MAT///////////////8wBP///////////////zAAAAAAAAAAAAf/////",
"IAAAAAAAAAAAn/////QAAAAAAAAAAAv////+MAAAAAAAAAABz////9EAAAAAAAAAAC3////7EAAAAAAAAAAD7////6AAAAAAAAAAAF/////4AAAAAAAAAAAH/////2AAAAAAAAAAAJ/////0AAAAAAAAAAAK////",
"/jAAAAAAAAAAAc/////SAAAAAAAAAAAt/////BAAAAAAAAAAA+////+gAAAAAAAAAABf////+AAAAAAAAAAAA/////9gAAAAAAAAAAAE////////////////MAT///////////////8wBP///////////////zAE",
"////////////////MAT///////////////8wAABM//////////+zAAAACP////////////9gAABP//////////////MAAM//////////////+gAA///////////////+AAD///IAAAAACf////8AAf//8gAAAAG/",
"/////wAB///yAAAALf//////AAH///IAAATv//////8AAf//8gAAb////////wAB///yAAj////+b///AAH///IAv////8E///8AAf//8h3////6AD///wAB///17////3AAP///AAH////////1AAA///8AAf//",
"/////jAAAD///wAB///////BAAAAP///AAH/////+gAAAAA///8AAf////+AAAAAAD///wAA////////////////AAD///////////////0AAL//////////////+QAAP//////////////yAAAG////////////",
"/1AAAAA7//////////+zAAAAAAAI///0AAAAb///9AAAA/////QAAB7////0AADP////9AAK//////QAf//////0Bf//////9C////v///RoiIiB///0AAAAAP//9AAAAAD///QAAAAA///0AAAAAP//9AAAAAD/",
"//QAAAAA///0AAAAAP//9AAAAAD///QAAAAA///0AAAAAP//9AAAAAD///QAAAAA///0AAAAAP//9AAAAAD///QAAAAA///0AABc//////////+0AAAACv////////////9wAABv//////////////MAAN//////",
"////////+gAA///////////////+AAH///IAAAAAAAA///8AAf//8gAAAAAAAD///wAAAAAAAAAAAAAAP///AAAAAAAAAAAAAAA///8AAAAAAAAAAAAAAD///wAAAAAAAAAAAAAAP///AAAAXP////////////4A",
"AAr/////////////+gAAb//////////////zAADf/////////////3AAAP////////////+0AAAB///yAAAAAAAAAAAAAAH///IAAAAAAAAAAAAAAf//8gAAAAAAAAAAAAAB///yAAAAAAAAAAAAAAH/////////",
"//////8AAf///////////////wAB////////////////AAH///////////////8AAf///////////////wAAAGz/////////+0AAAAAL////////////9wAAAI//////////////MAAA//////////////+gAAL/",
"/////////////9AAA///8AAAAAAABP//4AAD///wAAAAAAAE///gAAAAAAAAAAAAAAT//+AAAAAAAAAAAAAABP//4AAAAAAAAAAAAAAE///gAAAAA////////////9AAAAAD////////////wAAAAAP/////////",
"///zAAAAA/////////////oAAAAD/////////////QAAAAAAAAAAAAAAX//9AAAAAAAAAAAAAABf//0AAAAAAAAAAAAAAF///QAD///wAAAAAAAAX//9AAP///AAAAAAAABf//0AAv///////////////AAA7///",
"///////////5AAB///////////////IAAAv/////////////UAAAAGz//////////7MAAAAAAAAAAAA+//8QAAAAAAAAAABP///xAAAAAAAAAABP////EAAAAAAAAABf////8QAAAAAAAABv/////xAAAAAAAAB/",
"//////EAAAAAAACP//////8QAAAAAACf///////xAAAAAACv////v///EAAAAAC/////gv//8QAAAAHP////cC///xAAAAHf////YAL///EAAALf////UAAv//8QAALv////QAAC///xAADP//////////////UM",
"//////////////9Qz//////////////1DP//////////////UM//////////////9QAAAAAAAAAC///xAAAAAAAAAAAAL///EAAAAAAAAAAAAv//8QAAAAAAAAAAAC///xAAAAAAAAAAAAL///EAAAAAAAAAAAAv",
"//8QAAAB////////////////AAH///////////////8AAf///////////////wAB////////////////AAH///////////////8AAf//8gAAAAAAAAAAAAAB///yAAAAAAAAAAAAAAH///IAAAAAAAAAAAAAAf//",
"8gAAAAAAAAAAAAAB///yAAAAAAAAAAAAAAH/////////////tAAAAf//////////////gAAB///////////////0AAH///////////////sAAf///////////////gAAAAAAAAAAAAAAP///AAAAAAAAAAAAAAA/",
"//8AAAAAAAAAAAAAAD///wAB///yAAAAAAAAP///AAD///IAAAAAAAA///8AAP///////////////gAAz//////////////7AABf//////////////QAAAn/////////////gAAAAFz//////////7QAAAAAXP//",
"////////QAAAAAn///////////9AAAAAX////////////0AAAADP////////////QAAAAP////////////9AAAAB///yAAAAAAAAAAAAAAH///IAAAAAAAAAAAAAAf//8gAAAAAAAAAAAAAB///yAAAAAAAAAAAA",
"AAH///IAAAAAAAAAAAAAAf////////////+0AAAB//////////////+AAAH///////////////QAAf//////////////+wAB///////////////+AAH///IAAAAAAAA///8AAf//8gAAAAAAAD///wAB///yAAAA",
"AAAAP///AAH///IAAAAAAAA///8AAf//8gAAAAAAAD///wAA///////////////+AADP//////////////sAAF//////////////9AAACf////////////+AAAAAXP//////////tAAA7//////////YEADv////",
"///////RAO////////////sA7////////////yDv////////////YAAAAAAAAAAM//9gAAAAAAAAAAz//3AAAAAAAAAADP//cAAAAAAAAAAM//9wAAAAAAAAAAz//3AAAAAAAAAADP//cAAAAAAAAAAM//9wAAAA",
"AAAAAAz//3AAAAAAAAAADP//cAAAAAAAAAAM//9wAAAAAAAAAAz//3AAAAAAAAAADP//cAAAAAAAAAAM//9wAAAAAAAAAAz//3AAAAAAAAAADP//cAAAAAAAAAAM//9wAAAAAAAAAAz//3AAAAAAAAAADP//cAAA",
"AAAAAAAM//9wAAAAAAAAAAz//3AAAFz//////////8QAAAAJ/////////////3AAAF//////////////9QAAz//////////////8AAD///////////////8AAf//8gAAAAAAAD///wAB///yAAAAAAAAP///AAH/",
"//IAAAAAAAA///8AAf//8gAAAAAAAD///wAA///yAAAAAAAAP///AAD///////////////4AAM//////////////+gAAn//////////////3AADv//////////////wAAP///////////////wAB///yAAAAAAAA",
"P///AAH///IAAAAAAAA///8AAf//8gAAAAAAAD///wAB///yAAAAAAAAP///AAH///IAAAAAAAA///8AAP///////////////gAAz//////////////7AABf//////////////QAAAn/////////////cAAAAFz/",
"/////////7QAAAAAbP//////////swAAAAr/////////////YAAAf//////////////yAADv//////////////kAAf///////////////QAC///xAAAAAAAAX//9AAL///EAAAAAAABf//4AAv//8QAAAAAAAF//",
"/gAC///xAAAAAAAAX//+AAL///EAAAAAAABf//4AAf///////////////gAA7//////////////+AAB///////////////4AAAr//////////////gAAAGz////////////+AAAAAAAAAAAAAABf//4AAAAAAAAA",
"AAAAAF///gAAAAAAAAAAAAAAX//+AAAAAAAAAAAAAABf//4AAAAAAAAAAAAAAF///QAB///////////////9AADP//////////////kAAD//////////////8gAAB/////////////9gAAAATP//////////swAA",
"AAAAAAAAAAj8AAAAAAAAAF/8AAAAAAAAAv/8AAAAAAAAHf/8AAAAAAAAv//8AAAAAAAI///5AAAAAABf///AAAAAAAL///4QAAAAAA3///MAAAAAAL///2AAAAAACP//+gAAAAAAX///wAAAAAAC///+EAAAAAAN",
"///0AAAAAAC///9wAAAAAAj///oAAAAAAE///9AAAAAAAv///iAAAAAADf//9AAAAAAAr///cAAAAAAAz//6AAAAAAAAz//QAAAAAAAAz/4gAAAAAAAAz/QAAAAAAAAAz3AAAAAAAAAAAP////////8wAP//////",
"//8wAP////////8wAP////////8wAP////////8wAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAv//8AL///AC///wAv//8AL/",
"//AC///wAv//8AL///AC///wAv//8AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAC///wAv//8AL///AC///wAv//8AL///AC///wAv//8AL///AC///wAv//4AL//5AC//4QAv/iAALX",
"AAAA///yAP//8gD///IA///yAP//8gD///IA///yAP//8gD///IA///yAP//8gD///IA///yAP//8gD///IA///yAP//8gCqqqEAAAAAAAAAAAD///IA///yAP//8gD///IA///yD///////////xgAA////////",
"////+wAP////////////9wD/////////////4A//////////////IAAAAAAAAAAA///zAAAAAAAAAAAP//8wAAAAAAAAAAD///MAAAAAAAAAAA///zAAAAAAAAAAAP//8wAAAAAAAAAAD///MAAAAZ7////////y",
"AAAD7/////////4AAADf/////////3AAAF//////////sAAACf////////xgAAAAr//5AAAAAAAAAAAK//+QAAAAAAAAAACv//kAAAAAAAAAAAAAAAAAAAAAAAAAAK//+QAAAAAAAAAACv//kAAAAAAAAAAAr//5",
"AAAAAAAAAAAK//+QAAAAAAAAAACv//kAAAAAAAAAAAB9//AAC///8ACP///wAP////AC////8AP///VAA///8AAD///wAAP///AAA///8AAD///wAAP///AAA///8AAD///wAAP///AAA///8AAD///wAAP///AA",
"A///8AAD///1QAL////wAP////AAj///8AAL///wAAB9//AB//xQAAH///kAAf///2AB////0AH////wAFb///EAAv//8QAC///xAAL///EAAv//8QAC///xAAL///EAAv//8QAC///xAAL///EAAv//8QAC///x",
"AAL///EAAv//8QBW///xAf////AB////0AH///9gAf//+QAB//xQAAACrv//xQAAAAAAAACvkAAAA//////3AAAAAAABz/kAAADf//////IAAAAAAt//kAAAP///////cAAAAAPv//kAAAX//gAK//kAAAAF////",
"kAAAb//gAK//oAAABv////YAAAb//gAK//oAAAj////2AAAAX//gAK//kAAK////9AAAAAP///////cAHP///+MAAAAADf//////IC3////RAAAAAAA//////3A+////sQAAAAAAACrv//xAT////6AAAAAAAAAA",
"AAAAAG////+AAAAAAAAAAAAAAACP////YI3//9cAAAAAAAAAr////0Hf////+wAAAAAAAc////4wn//////2AAAAAAHf///9IA7//////8AAAAAD7////BAA//8wBf/+AAAABP////oAAB//8wBf/+AAAAT////4",
"AAAB//8wBf/+AAAAf///9gAAAA//8wBf/+AAAAf///UAAAAA7//////7AAAAf//jAAAAAAj//////2AAAAf/0gAAAAAADf////+wAAAAf8EAAAAAAAAI7//9cAAAAAAP//8wAAAAAP//8wAAAAAP//8wAAAAAP//",
"8wAAb////////8b////////8b////////8b////////8b////////8AAAP//8wAAAAAP//8wAAAAAP//8wAAAAAP//8wAAAAAP//8wAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAP//9AAAAAAAAAAAAA",
"AE///wAAAAAAAAAAAAAAj//8AAAAAAAAAAAAAADP//gAAAAAAAAAAAAAAP//9AAAAAAAAAAAAAAE///xAAAAAAAAAAAAAAj//8AAAAAAAAAAAAAAAAAAAAAAAAAAAABL///////////YAAAACP/////////////R",
"AABP//////////////sAAM///////////////yAA////////////////YAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAA",
"AAAADv//cAD///MAAAAAAAAO//9wAP///////////////3AA////////////////cAD///////////////9wAP///////////////3AA////////////////cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA",
"///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AA///zAAAAAAAADv//cAD///MAAAAAAAAO//9wAP//8wAAAAAAAA7//3AAAAAAAADv//cAAAAAAAAAAAAB///zAAAAAAAAAAAABf//8AAA",
"AAAAAAAAAAn//7AAAAAAAAAAAAAN//9wAAAAAAAAAAAAH///MAAAAAAAAAAAAF///wAAAAAAAAAAAAAAAAAAAAAAAAD//////////////5AA//////////////+QAP//////////////kAD//////////////5AA",
"//////////////+QAP//9QAAAAAAAAAAAAD///UAAAAAAAAAAAAA///1AAAAAAAAAAAAAP//9QAAAAAAAAAAAAD///UAAAAAAAAAAAAA////////////8wAAAP////////////MAAAD////////////zAAAA////",
"////////8wAAAP////////////MAAAD///UAAAAAAAAAAAAA///1AAAAAAAAAAAAAP//9QAAAAAAAAAAAAD///UAAAAAAAAAAAAA///1AAAAAAAAAAAAAP//////////////kAD//////////////5AA////////",
"//////+QAP//////////////kAD//////////////5AAL///IAb//+AAr//6AA7//2AC///yAG///gAK//+gAAAAAAAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI//",
"/AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAI///AAAAAAAAAAA3//3AAAAAAAAAAAAAAH///QAAAAAAAAAAAAABf//8AAAAAAAAAAAAAAJ///AAAAAAAAAAA",
"AAAA3//4AAAAAAAAAAAAAAH///QAAAAAAAAAAAAABf//8AAAAAAAAAAAAAAAAAAAAAAAAAAAAFz//////////9YAAAAK/////////////7AAAG//////////////+QAA7///////////////AAH/////////////",
"//9AAv//8QAAAAAAAA///0AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EA",
"AAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9AAf///////////////0AA7///////////////",
"AABv//////////////kAAAr/////////////wAAAAGz//////////9cAAAAAAAAAAI///QAAAAAAAAAAAAAAv//5AAAAAAAAAAAAAAD///UAAAAAAAAAAAAAA///8QAAAAAAAAAAAAAH///QAAAAAAAAAAAAAAv/",
"/5AAAAAAAAAAAAAAD///UAAAAAAAAAAAAAAAAAAAAAAAAAAC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC",
"///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAA",
"AA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9QAv//8QAAAAAAAA///1AC///xAAAAAAAAD///UAL///EAAAAAAAAP//9AAf///////////////0AA7///////////////AABv//////////////kAAAr/",
"////////////wAAAAGz//////////9cAAAAAAAF8/qMAAAAAAAAAAAAACP///8UAOzAAAAAAAAAI////////MAAAAAAAAAj///////8wAAAAAAAAB3EBfv///zAAAAAAAAAAAAAAbP+2AAAAAAAAAAAAAAAAAAAA",
"AAAAAAAAAAAAAAAAAAAAAAAB///7AAAAAAAAD///YAH///+QAAAAAAAP//9gAf////YAAAAAAA///2AB/////zAAAAAAD///YAH/////4QAAAAAP//9gAf/////9AAAAAA///2AB//////+gAAAAD///YAH/////",
"//gAAAAP//9gAf///P///1AAAA///2AB///zz///8wAAD///YAH///Ie///+EAAP//9gAf//8gP////AAA///2AB///yAF////kAD///YAH///IACP///3AP//9gAf//8gAAv///9A///2AB///yAAAN///+L///",
"YAH///IAAALv///f//9gAf//8gAAAE///////2AB///yAAAABv//////YAH///IAAAAAn/////9gAf//8gAAAAAL/////2AB///yAAAAAAHf////YAH///IAAAAAAC////9gAf//8gAAAAAABP///2AB///yAAAA",
"AAAAf///YAwjDAA6FwAAMAAmAN8mIQAAAAAxABIA3xIhcwIAADIAJgDfJiGcAwAAMwAmAN8mIQ8GAAA0ACIA3yIhgggAADUAJgDfJiGzCgAANgAmAN8mISYNAAA3AB4A3x4hmQ8AADgAJgDfJiGIEQAAOQAmAN8m",
"IfsTAAAtABgA7xgRbhYAACAADwAADwA6FwAAAAAAS+/////////////+kwAAAAAAC/////////////////+AAAAAAL//////////////////+AAAAAf///////////////////8wAAAO////////////////////",
"sAAAP/////////////////////AAAF/////////////////////xAABv///6AAAAAAAABP//////8gAAb///+gAAAAAAAH////////IAAG////oAAAAAAAn////////yAABv///6AAAAAAHP////////8gAAb///",
"+gAAAAAt//////////IAAG////oAAAAE///////////yAABv///6AAAAb//////j7///8gAAb///+gAACf/////9EO////IAAG////oAAL//////sADv///yAABv///6AC3/////+AAA7///8gAAb///+gPv////",
"/2AAAO////IAAG////pv/////+MAAADv///yAABv///+//////0gAAAA7///8gAAb/////////+xAAAAAO////IAAG/////////5AAAAAADv///yAABv////////YAAAAAAA7///8gAAb///////9AAAAAAAAO//",
"//IAAG///////SAAAAAAAADv///yAABf////////////////////8gAAX/////////////////////EAAC/////////////////////gAAAN////////////////////kAAABf///////////////////yAAAACf",
"//////////////////YAAAAACf////////////////9gAAAAAAA67/////////////2SAAAAAAAAAADP////AAAAAAr/////AAAAAH//////AAAABf//////AAAAP///////AAAB7///////AAAM////////AACv",
"////////AAj/////////AG//////////A///////////Lv////9f////aZmZmZUf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf",
"////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAAAAf////AAAAS+//////",
"///////+kwAAAAAAC/////////////////+AAAAAAM//////////////////+QAAAAf///////////////////9AAAAO////////////////////sAAAP/////////////////////AAAF//////////////////",
"///xAABv///6AAAAAAAAAAAA7///8gAAb///+gAAAAAAAAAAAO////IAAG////oAAAAAAAAAAADv///yAAAAAAAAAAAAAAAAAAAA7///8gAAAAAAAAAAAAAAAAAAAO////IAAAAAAAAAAAAAAAAAAADv///yAAAA",
"AAAAAAAAAAAAAAAA7///8gAAAABb7/////////////////EAAAAc///////////////////wAAAA3///////////////////sAAACf///////////////////zAAAA////////////////////kAAABP////////",
"//////////+AAAAAX/////////////////6jAAAAAG////oAAAAAAAAAAAAAAAAAAABv///6AAAAAAAAAAAAAAAAAAAAb///+gAAAAAAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAAAAAABv///6AAAAAAAAAAAA",
"AAAAAAAAb/////////////////////IAAG/////////////////////yAABv////////////////////8gAAb/////////////////////IAAG/////////////////////yAABv////////////////////8gAA",
"b/////////////////////IAAAAAbO/////////////HEAAAAAAALf///////////////+QAAAAAAe//////////////////MAAAAAr//////////////////9AAAAAf///////////////////1AAAAb///////",
"////////////+QAAAI////////////////////sAAACf///3AAAAAAAAAABf///7AAAAn///9wAAAAAAAAAAX///+wAAAJ////cAAAAAAAAAAF////sAAAAAAAAAAAAAAAAAAABf///7AAAAAAAAAAAAAAAAAAAA",
"X///+wAAAAAAAAAAAAAAAAAAAF////sAAAAAAAL////////////////7AAAAAAAC////////////////+QAAAAAAAv////////////////kAAAAAAAL/////////////////IAAAAAAC/////////////////5AA",
"AAAAAv/////////////////QAAAAAAL/////////////////8AAAAAAAAAAAAAAAAAAAAf////AAAAAAAAAAAAAAAAAAAAH////wAAAAAAAAAAAAAAAAAAAB////8AAAAAAAAAAAAAAAAAAAAf////AAAJ////cA",
"AAAAAAAAAAH////wAACf///3AAAAAAAAAAAB////8AAAj////////////////////+AAAH/////////////////////QAAA/////////////////////gAAADP///////////////////yAAAALv////////////",
"//////YAAAAAPf////////////////9wAAAAAABs//////////////2SAAAAAAAAAAAAAAAAAK////IAAAAAAAAAAAAAAAAL////8gAAAAAAAAAAAAAAAc/////yAAAAAAAAAAAAAAAt//////IAAAAAAAAAAAAA",
"A+//////8gAAAAAAAAAAAABP///////yAAAAAAAAAAAABf////////IAAAAAAAAAAABv////////8gAAAAAAAAAACP/////////yAAAAAAAAAACf//////////IAAAAAAAAACv//////////8gAAAAAAAAHP////",
"//fv///yAAAAAAAAHf//////UO////IAAAAAAALf/////+MA7///8gAAAAAAPv/////8EADv///yAAAAAAT//////6AAAO////IAAAAAX//////4AAAA7///8gAAAAb//////1AAAADv///yAAAAf///////////",
"////////+QC////////////////////5AL////////////////////kAv///////////////////+QC////////////////////5AL////////////////////kAv///////////////////+QAAAAAAAAAAAAAA",
"7///8gAAAAAAAAAAAAAAAADv///yAAAAAAAAAAAAAAAAAO////IAAAAAAAAAAAAAAAAA7///8gAAAAAAAAAAAAAAAADv///yAAAAAAAAAAAAAAAAAO////IAAAAAAAAAAAAAAAAA7///8gAAAAAAAAAAAAAAAADv",
"///yAAAAAG/////////////////////yAABv////////////////////8gAAb/////////////////////IAAG/////////////////////yAABv////////////////////8gAAb/////////////////////IA",
"AG/////////////////////yAABv///6AAAAAAAAAAAAAAAAAAAAb///+gAAAAAAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAAAAAABv///6AAAAAAAAAAAAAAAAAAAAb///+gAAAAAAAAAAAAAAAAAAAG////oA",
"AAAAAAAAAAAAAAAAAABv/////////////////qMAAAAAb///////////////////kAAAAG////////////////////oAAABv////////////////////UAAAb////////////////////8AAAG//////////////",
"///////wAABv////////////////////8QAAAAAAAAAAAAAAAAAAAO////IAAAAAAAAAAAAAAAAAAADv///yAAAAAAAAAAAAAAAAAAAA7///8gAAAAAAAAAAAAAAAAAAAO////IAAG////oAAAAAAAAAAADv///y",
"AABv///6AAAAAAAAAAAA7///8gAAX/////////////////////EAAE/////////////////////wAAAP////////////////////wAAACf///////////////////1AAAADf//////////////////oAAAAAHP//",
"//////////////+QAAAAAABb7/////////////6jAAAAAAAAW+//////////////IAAAAAAAG////////////////yAAAAAAAM////////////////8gAAAAAAj/////////////////IAAAAAAP////////////",
"/////yAAAAAAT/////////////////8gAAAAAF//////////////////IAAAAABv///6AAAAAAAAAAAAAAAAAAAAb///+gAAAAAAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAAAAAABv///6AAAAAAAAAAAAAAAA",
"AAAAb///+gAAAAAAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAAAAAABv/////////////////qMAAAAAb///////////////////kAAAAG////////////////////oAAABv////////////////////UAAAb///",
"/////////////////8AAAG/////////////////////wAABv////////////////////8QAAb///+gAAAAAAAAAAAO////IAAG////oAAAAAAAAAAADv///yAABv///6AAAAAAAAAAAA7///8gAAb///+gAAAAAA",
"AAAAAO////IAAG////oAAAAAAAAAAADv///yAABv///6AAAAAAAAAAAA7///8gAAX/////////////////////EAAE/////////////////////wAAAP////////////////////wAAACP//////////////////",
"/1AAAADP//////////////////oAAAAAG/////////////////+QAAAAAABb7/////////////6jAAAA3//////////////HAAAA3///////////////4wAA3////////////////yAA3////////////////8AA",
"3/////////////////MA3/////////////////gA3/////////////////kAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oA",
"AAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oA",
"AAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oA",
"AAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAAAAAAAAAAG////oAAAAAW+/////////////+pAAAAAAAG/////////////////+gAAAAAM//////",
"////////////+wAAAAj///////////////////9gAAAP////////////////////0AAAT/////////////////////EAAF/////////////////////yAABv///6AAAAAAAAAAAA7///8gAAb///+gAAAAAAAAAA",
"AO////IAAG////oAAAAAAAAAAADv///yAABv///6AAAAAAAAAAAA7///8gAAb///+gAAAAAAAAAAAO////IAAG////oAAAAAAAAAAADv///yAABf////////////////////8QAAP/////////////////////AA",
"AA7///////////////////+gAAAL////////////////////cAAAH////////////////////9AAAE/////////////////////wAABf////////////////////8gAAb///+gAAAAAAAAAAAO////IAAG////oA",
"AAAAAAAAAADv///yAABv///6AAAAAAAAAAAA7///8gAAb///+gAAAAAAAAAAAO////IAAG////oAAAAAAAAAAADv///yAABv///6AAAAAAAAAAAA7///8gAAX/////////////////////EAAE//////////////",
"///////wAAAP////////////////////sAAACP///////////////////0AAAADP//////////////////kAAAAAG/////////////////+QAAAAAABb7/////////////6jAAAAAAAAbO/////////////9kgAA",
"AAAALf////////////////9wAAAAAe//////////////////9wAAAAv///////////////////8gAAAv////////////////////kAAAb////////////////////9AAAH/////////////////////wAACP///5",
"AAAAAAAAAAAA////8AAAj///+QAAAAAAAAAAAP////AAAI////kAAAAAAAAAAAD////wAACP///5AAAAAAAAAAAA////8AAAj///+QAAAAAAAAAAAP////AAAI////kAAAAAAAAAAAD////wAAB/////////////",
"////////8AAAb/////////////////////AAAB/////////////////////wAAAK////////////////////8AAAAe////////////////////AAAAAt///////////////////wAAAAAGzv////////////////",
"8AAAAAAAAAAAAAAAAAAAAP////AAAAAAAAAAAAAAAAAAAAD////wAAAAAAAAAAAAAAAAAAAA////8AAAAAAAAAAAAAAAAAAAAP////AAAAAAAAAAAAAAAAAAAAD////wAAAAAAAAAAAAAAAAAAAA////8AAAj///",
"//////////////////AAAE/////////////////////QAAAN////////////////////kAAABf///////////////////yAAAACf//////////////////cAAAAACf////////////////9wAAAAAABL7///////",
"//////6SAAAAAE////////////4AAE////////////4AAE////////////4AAE////////////4AAE////////////4AAE////////////4AAE////////////4AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA",
"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAABAxzACcXAAAgAAUAAAUAAAAAACEAAwD1AwsA",
"AAAAIgAGAPUGCxEAAAAjAAwA9QwLMgAAACQADAD0DA50AAAAJQAOAPUOC8gAAAAmAA4A9Q4LFQEAACcAAwD1AwtiAQAAKAAEAPUEC3MBAAApAAQA9QQLiQEAACoABwD1CAufAQAAKwAGAPkHB8sBAAAsAAMA/gME",
"5AEAAC0ACAD7CAXqAQAALgADAP4DAv4BAAAvAAgA9QgLAQIAADAADQD1DQstAgAAMQAGAPUGC3UCAAAyAAwA9QwLlgIAADMADAD1DAvYAgAANAALAPULCxoDAAA1AAwA9QwLVwMAADYADAD1DAuZAwAANwAKAPUK",
"C9sDAAA4AA0A9Q0LEgQAADkADAD1DAtaBAAAOgADAPcDCZwEAAA7AAMA9wMLqgQAADwABwD3Bwm7BAAAPQAKAPkKB9sEAAA+AAcA9wgJ/gQAAD8ACgD1CgsiBQAAQAAMAPUMC1kFAABBAA0A9Q0LmwUAAEIADAD1",
"DAvjBQAAQwAMAPUMCyUGAABEAA0A9Q0LZwYAAEUACwD1CwuvBgAARgALAPULC+wGAABHAAwA9QwLKQcAAEgADQD1DQtrBwAASQADAPUDC7MHAABKAAwA9QwLxAcAAEsADAD1DAsGCAAATAAMAPUMC0gIAABNAA4A",
"9Q4LiggAAE4ADAD1DAvXCAAATwAMAPUMCxkJAABQAAwA9QwLWwkAAFEADQD1DQudCQAAUgAMAPUMC+UJAABTAAwA9QwLJwoAAFQACwD1DAtpCgAAVQAMAPUMC6sKAABWAA8A9Q8L7QoAAFcAEgD1EgtACwAAWAAM",
"APUMC6MLAABZAAwA9Q0L5QsAAFoADAD1DAstDAAAWwAEAPUEC28MAABcAAgA9QgLhQwAAF0ABAD1BAuxDAAAXwAMAAAMAscMAABgAAMA8QQP0wwAAGEACgD3CgnxDAAAYgAKAPQKDB4NAABjAAoA9woJWg0AAGQA",
"CgD0CgyHDQAAZQAKAPcKCcMNAABmAAcA9AcM8A0AAGcACgD3CgwaDgAAaAAKAPQKDFYOAABpAAQA9AQMkg4AAGoABP30Bw+qDgAAawAKAPQKDN8OAABsAAUA9AUMGw8AAG0ADwD3Dwk5DwAAbgAKAPcKCX0PAABv",
"AAoA9woJqg8AAHAACgD3CgzXDwAAcQAKAPcKDBMQAAByAAgA9wgJTxAAAHMACgD3CglzEAAAdAAHAPQHDKAQAAB1AAoA9woJyhAAAHYADAD3DAn3EAAAdwAQAPcQCS0RAAB4AAoA9woJdREAAHkACgD3CgyiEQAA",
"egAKAPcKCd4RAAB7AAQA9QQLCxIAAHwAAwD0Aw4hEgAAfQAEAPUFCzYSAAB+AAYA+wYFUhIAAOEACwDzCw1hEgAA6QAKAPMKDakSAADtAAMA8wQN6hIAAPMACgDzCg0EEwAA+gAKAPMKDUUTAADBAA0A8Q0PhhMA",
"AMkACwDxCw/oEwAAzQADAPEEDzsUAADTAAwA8QwPWRQAANoADADxDA+zFAAA8QALAPQLDA0VAADRAAwA8gwOTxUAAPwACgD0CgyjFQAA3AAMAPIMDt8VAAC/AAoA9QoLMxYAAKEAAwD1AwtqFgAAsAAHAPUHC3sW",
"AAAmIAkA/gkCohYAABMgCwD7CwWrFgAAFCAMAPsMBccWAACsIAwA9QwL5RYAAC/S/S/S/S/S/S/R2wAC/S/QH9v0H9v0H9v0AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAADPMC/QAAL9AI9gH//////1H//////1",
"AB/QB/cAAF+QC/MAAI+TH/AAj//////gj//////gB/gA3xAADfID/AAAAAAv0AAACf////5gX//////xf3Av0Azzf3Av0AAAf3Av0AAAX/////5gCf/////xAAAv0Azzf3Av0AzzX//////xCv////5wAAAv0AAA",
"AAAv0AAABu/kAAAHkB///gAAn5BPYI8gC/9AT2CPId/jAB///z79EAAG7+n/sAAAAABv+T3/oAAI/3DP//YAr/UA7AL4Af4wAM//9gHSAAA9/6AAv////lAACP/////wAAr1AAAO8QAK9QAAAAAACf5gAAAAAB//",
"/mADhAA/wq/+Z/cAP8ACr//3AD/AAAO//3Af///////1Bu////+ilB/R/R/QAAAAAAAAAAAAAAAABuof+j/AP8A/wD/AP8A/wD/AH/oG6i+xL/kE+wT7BPsE+wT7BPsE+y/5L7EAP8AABU/CQF///+Bd//+xAv/6",
"AAv7/0ACsWgAAAAAAAAAAAAAAAAAAAAAAAC/QAAL9ADP//9s///2AL9AAAv0AAAAAAA/w/w/krEf///wH///8AAAAAAAAAAAAAAAAD/D/AAAACsAAAHcAAAL9wAAn6AABv0AAD/iAAHvQAAM9wAAr6AAAOwAAADB",
"AAAABe////+gAP//////YC/QAAHP+AL9AALf/4Av0ATvyPgC/Qb/sG+AL9j/kAb4Av//cABvgC//UAAG+AD//////2AF7////6AAAD/3Ae/3DP/3n9n3AAj3AAj3AAj3AAj3AAj3AAj3AAj3Be////+gD//////1",
"L9AAAAb4AAAAAAb4AAAAAAb4Bu/////2D/////+gL9AAAAAAL9AAAAAAL//////4L//////4Bu////5AH//////gP8AAAA7wAAAAAA7xAF/////wAF/////yAAAAAAf3AAAAAAf3P8AAAAf3H//////1Be////+Q",
"AAAAj9AAAACv/QAAAL//0AABz/j9AALv4x/QA++xAf0A7/////9e//////UAAAAf0AAAAAH9AAAAAB/QAC//////+C//////+C/QAAAAAC/QAAAAAC//////oC//////9QAAAAAG+AAAAAAG+C/QAAAG+A//////",
"9gXv////oAXv///9AA/////9AC/QAAAAAC/QAAAAAC//////oC//////9S/QAAAG+C/QAAAG+C/QAAAG+A//////9gXv////oP////1A/////+AAAAAP8AAAAA/wAAAAD/AAAAAP8AAAAA/wAAAAD/AAAAAP8AAA",
"AA/wAAAAD/AF7////6AA//////9wL9AAAAb4Av0AAABvgB/QAAAG+AD//////1Av//////gC/QAAAG+AL9AAAAb4AP//////YAXv////oAAG7////5Af//////U/wAAAB/c/wAAAB/c/wAAAB/cf//////cG7///",
"//cAAAAAB/cAAAAAB/cf//////UF7////5A/w/wAAAAAAAAAA/w/wD+z+wAAAAAAAAAD2T+z+TsQAAAIUABe9QPP+yn/1QDv0AAJ/9UAA8/8IABe9QAACFAf////sB////+wAAAAAAAf////sB////+wAAAAAAAA",
"AAAAABoQAAAf+AAACf/lAAA8/8EAAK/zADz/wQn/5QAf9wAAGhAAAI/////Cj/////oAAAAC/QAAAAL9AAAAAv0ATf//+gDv///CAP8AAAAAAAAAAAD/AAAAAP8AAAAF7////6AP//////Yv0AAABvgv0I/8Jvgv",
"0///pvgv1fIMxvgv0/////gv0I////gv0AAAAAAP//////gF7/////gF7////7EA//////+AH9AAAAX6Av0AAABfoC/QAAAF+gL//////6Av//////oC/QAAAF+gL9AAAAX6Av0AAABfoC/QAAAF+gAf/////mAf",
"//////Ef0AAADPMf0AAADPQf//////Mf//////Uf0AAABfof0AAABfsf0AAABfof//////gf/////7EF7/////kP//////kv0AAAAAAv0AAAAAAv0AAAAAAv0AAAAAAv0AAAAAAv0AAAAAAv0AAAAAAP//////kF",
"7/////kv/////7EC//////+AL9AAAAX6Av0AAABfoC/QAAAF+gL9AAAAX6Av0AAABfoC/QAAAF+gL9AAAAX6Av//////gC//////sQAv/////8L//////C/QAAAAAv0AAAAAL9AAAAAC/////0Av////9AL9AAAA",
"AC/QAAAAAv/////8L//////AL//////C//////wv0AAAAAL9AAAAAC/QAAAAAv////9AL/////QC/QAAAAAv0AAAAAL9AAAAAC/QAAAAAAXv////sA//////9y/QAAAF+i/QAAAAAC/QAAAAAC/QAAz/+i/QAAz/",
"+i/QAAAF+i/QAAAF+g//////+AXv////sS/QAAAB/gL9AAAAH+Av0AAAAf4C/QAAAB/gL9AAAAH+Av//////4C///////gL9AAAAH+Av0AAAAf4C/QAAAB/gL9AAAAH+AC/S/S/S/S/S/S/S/S/S/S/QAAAAAC/Q",
"AAAAAC/QAAAAAC/QAAAAAC/QAAAAAC/QAAAAAC/QAAAAAC/QAAAAAC/Q/wAAAC/Q3/////+wTf////wgL9AAAE/yL9AAAe9wL9AADPoAL9AAf8AAL9AD/hAAL///9gAAL////hAAL9AD/8AAL9AAP/oAL9AABP9w",
"L9AAAF/yL9AAAAAAL9AAAAAAL9AAAAAAL9AAAAAAL9AAAAAAL9AAAAAAL9AAAAAAL9AAAAAAL9AAAAAAL//////6L//////6L/YAAACf8C//QAAG//Av//IAT//wL9v9Eu+P8C/Q3837D/Av0B7/0A/wL9AD/hAP",
"8C/QAFMAD/Av0AAAAA/wL9AAAAAP8C/QAAAAD/Av9gAABfov/0AABfov/+IABfov2/0ABfov0N+wBfov0C74Bfov0AT/Vfov0ABv+fov0AAJ//ov0AAAv/ov0AAAHfoG7////6Af//////cvwAAABvk/wAAABvk/",
"wAAABvk/wAAABvk/wAAABvk/wAAABvkvwAAABvkf//////cG7////7Av/////7Ev//////gv0AAABfov0AAABfov0AAABfov//////gv/////7Av0AAAAAAv0AAAAAAv0AAAAAAv0AAAAAAG7////6AB//////9w",
"L8AAAAb5A/wAAABvkD/AAAAG+QP8AAAAb5A/wAAABvkD/AAAAG+QL8AAAAb5Af///////gbv/////+Av/////7Av//////cv0AAABvkv0AAABvov0AAABvkv//////cv/////7Av0ABP9QAv0AAH/yAv0AAAv9Av",
"0AAAHfgG7////6Af//////Y/wAAAB/g/wAAAAAA/wAAAAAAf/////7AG7/////cAAAAAB/k/wAAAB/kf//////cG7////7C///////G///////EAAE+wAAAAAE+wAAAAAE+wAAAAAE+wAAAAAE+wAAAAAE+wAAAA",
"AE+wAAAAAE+wAAAAAE+wAAA/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvkvwAAABvkf//////cG7////7A/8gAAAADPgJ+gAAAAX+AB/zAAAA72AAf8AAAH/AAADvUAAf8w",
"AABf4ACfoAAAAM9wL/IAAAAD/xv4AAAAAAr9/gAAAAAAH/9gAAAAAACP0AAAAE/AAAX+AAAv4A7yAAv/UACPgAn4AB//oADvMAP+AG/P8QT9AADfMM9b9gn3AACPkv8F/A/yAAAv6PkA/3/AAAAM//QAr/9gAAAH",
"/+AAT/8QAAAB/4AADvsAAAAAvyAACfUAAD/0AAAv9gj/IAHfoACv4Qz8AAAN/K/hAAAC7/8wAAAAb/kAAAAC7/8wAAAN/K/hAACv4Qz8AAj/IAHfoD/0AAAv9m/hAAAI/QCvwAAF/yAB75AC/2AAA/9g36AAAAf/",
"z+EAAAAL//QAAAAAHvgAAAAAAM8wAAAAAAzzAAAAAADPMAAAAAAM8wAAAD//////+T//////+QAAAAHP9AAAAC7+IAAABP/BAAAAb/oAAAAI/4AAAACv9gAAABz/QAAAAD//////+T//////+T/7P/s/wD/AP8A/",
"wD/AP8A/wD/7P/vRAAAA7AAAAK+QAAAM9gAAAe9AAAA/4gAABv0AAACfoAAADPcAAAHsAAAAOz/6P/oF+gX6BfoF+gX6BfoF+j/6P/o///////g///////hvkC/QDvEAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA/",
"////oD/////3AAAABfkAAAAF+T/////5P/////k/wAAF+R/////5B+////k/wAAAAD/AAAAAP8AAAAA/////sD/////3P8AABfo/wAAF+j/AAAX6P8AABfo/wAAF+j/////3P////7AG7///+R/////5P7AAAAA/",
"sAAAAD+wAAAAP7AAAAA/sAAAAB/////5Bu////kAAAAM8wAAAAzzAAAADPML////84/////zr1AADPOvUAAM869QAAzzr1AADPOvUAAM84/////zG/////MG7///oB/////2P7AABfk/sAAF+T/////5P/////k/",
"sAAAAB/////5Bu////kG7/8h///yP8AAA///8j///yP8AAA/wAAD/AAAP8AAA/wAAD/AAAP8AAAI////kD/////1b5AACPdvkAAI92+QAAj3b5AACPdvkAAI90/////3CP////cAAAAI9wD////1AP///5A/wAAA",
"AD/AAAAAP8AAAAA/////sD/////3P8AABfo/wAAF+j/AAAX6P8AABfo/wAAF+j/AAAX6P8AABfo/wD/AAAArgD/AP8A/wD/AP8A/wD/AP8AAAP8AAA/wAAAAAAAP8AAA/wAAD/AAAP8AAA/wAAD/AAAP8AAA/wAA",
"D/AAAP8N///g3//UAD/AAAAAP8AAAAA/wAAAAD/AAARTP8AAb/M/wAX/UD/AT/YAP///cAA///+QAD/AP/kAP8AD74A/wAAu9j/AA/wAP8AD/AA/wAP8AD/AA/wAP8AD/AAf/5Bu+T///////7ED////////gD/A",
"AM8wBPoD/AAM8wBPoD/AAM8wBPoD/AAM8wBPoD/AAM8wBPoD/AAM8wBPoD/AAM8wBPoAP////7A/////9z/AAAX6P8AABfo/wAAF+j/AAAX6P8AABfo/wAAF+j/AAAX6Bu///6Af////9z+wAAX5P7AABfk/sAAF",
"+T+wAAX5P7AABfkf////9wbv//+gP////7A/////9z/AAAX6P8AABfo/wAAF+j/AAAX6P8AABfo/////9z////+wP8AAAAA/wAAAAD/AAAAAG/////KP////8r9AAA3yv0AADfK/QAAN8r9AAA3yv0AADfKf////",
"8hv////yAAAADfIAAAAN8gAAAA3yBu//+x////s/wAAAP8AAAD/AAAA/wAAAP8AAAD/AAAA/wAAABu///7Ef////+E+wAAAAT7AAAAAf////sAbv///3AAAABvk/////9wn///+wP8AAA/wAAD/AAAP///I///8j",
"/AAAP8AAA/wAAD/AAAP8AAAf//8gbv/yP8AABfo/wAAF+j/AAAX6P8AABfo/wAAF+j/AAAX6P8AABfkf////9wbv//+wb9AAAA32DfUAAF/gBf0AAN9QAN9gBv0AAE/gDvQAAAz3f8AAAAP+7zAAAAC/+wAAAAAv",
"8gAAT8AAT/MADfMO8wC/+gA/0Aj5Af//EJ9wAv8I/M+A7yAAz271X+b8AABv/+AO//YAAA//gAf/8QAACv8QAf+gAAAE+gAAn1AAP/QADfkI/iC/0ACv2v4QAAz/8wAABP+gAAAd//QAAL/Y/yAI/iC/0D/0AA35",
"b5AACPdvkAAI92+QAAj3b5AACPdvkAAI92+QAAj3X5AACPc/////9wj////3AAAACPcA7///9QDv//+gP/////o/////+gAAAc/1AAA+/TAABv+xAACf+AAADP9QAAA/////+j/////6BN0O/Q/wD/B/4K9gX+AP",
"8A/wDv0E3T/D/D/D/D/D/D/D/D/D/D/D/D/D/D+wA/9wBfoAX6AE/iAM9AT9EF+gBfoD/3A/sACP1yQwS/sAAAAAAAAAAAAAAB/gAAAABfoAAAAAj2AAAAAAAAAAP////6AD/////3AAAAAF+QAAAABfkD/////5",
"A/////+QP8AABfkB/////5AH7///+QAAAL9AAAAA/wAAAAP8AAAAAAAAAAbv//+gH/////Y/sAAF+T+wAAX5P/////k/////+T+wAAAAH/////kG7///+Qv0DvEv0AAAP8A/wD/AP8A/wD/AP8A/wD/AAABfoAAA",
"AJ9gAAAAzyAAAAAAAAAG7///oB/////3P7AABfk/sAAF+T+wAAX5P7AABfk/sAAF+R/////3Bu///6AAAF+gAAAAn2AAAADPMAAAAAAAAD/AAAX6P8AABfo/wAAF+j/AAAX6P8AABfo/wAAF+j/AAAX5H/////cG",
"7///sAAABPsAAAAAAH+AAAAAAAv0AAAAAAAAAAAABe////+xAP//////gB/QAAAF+gL9AAAAX6Av0AAABfoC//////+gL//////6Av0AAABfoC/QAAAF+gL9AAAAX6Av0AAABfoAAAAM8wAAAAD/AAAAAD+wAAAA",
"AAAAAC//////wv/////8L9AAAAAC/QAAAAAv0AAAAAL/////QC/////0Av0AAAAAL9AAAAAC//////wv/////8AO8R/gX6AAAC/QL9Av0C/QL9Av0C/QL9Av0C/QL9AAAAX6AAAAAAj3AAAAAAzzAAAAAAAAAAAG",
"7////6Af//////cvwAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvkvwAAABvkf//////cG7////7AAAAX6AAAAAAj3AAAAAAzzAAAAAAAAAAA/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvk/",
"wAAABvk/wAAABvk/wAAABvkvwAAABvkf//////cG7////7AAT+kzEAACEp7hAAAAAAAAA/////sAP/////cD/AAAX6A/wAAF+gP8AABfoD/AAAX6A/wAAF+gP8AABfoD/AAAX6AABf6DQAAAAgKf0AAAAAAAAAAv",
"9gAABfov/0AABfov/+IABfov2/0ABfov0N+wBfov0C74Bfov0AT/Vfov0ABv+fov0AAJ//ov0AAAv/ov0AAAHfoADvb6AAAO9voAAAAAAAA/wAAF+j/AAAX6P8AABfo/wAAF+j/AAAX6P8AABfo/wAAF+R/////3",
"Bu///7AAAO9voAAAAO9voAAAAAAAAAA/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvk/wAAABvkvwAAABvkf//////cG7////7AAAADfEAAAAN8QAAAAAAAAAADfEBv///8An///5QC/",
"QAAAAL9AAAAAv0AAAACf////+hv////6P8P8AALaP8P8P8P8P8P8P8AH7+QC///gX1CfFfUJ8S///gB+/kAAAAAAAAAAAAAAAAAAAAAAAAA/x/fPM/x/fPM//////AP/////wAAAAAAAAAAAAAAAAAAAAAAAP///",
"///3P//////3AAAAAAAAAAAAAAAAAAAAAAAAAE7////zAO/////zAP4AAAAAf/////oAf/////oAAP4AAAAAf/////oAf/////oAAP4AAAAAAO/////zAE7////zBA1zAP0cAAAgAAUAAAUAAAAAACEABAD0BAwA",
"AAAAIgAGAPQGDBgAAAAjAA4A9A4MPAAAACQADQDyDRCQAAAAJQAQAPQQDPgAAAAmABAA9BAMWAEAACcABAD0BAy4AQAAKAAFAPQFDNABAAApAAUA9AUM7gEAACoACAD0CQwMAgAAKwAHAPgICEICAAAsAAQA/gQE",
"YgIAAC0ACQD6CQZqAgAALgAEAP4EAoUCAAAvAAkA9AkMiQIAADAADgD0Dgy/AgAAMQAHAPQHDBMDAAAyAA4A9A4MPQMAADMADgD0DgyRAwAANAAMAPQMDOUDAAA1AA4A9A4MLQQAADYADgD0DgyBBAAANwALAPQL",
"DNUEAAA4AA4A9A4MFwUAADkADgD0DgxrBQAAOgAEAPYECr8FAAA7AAQA9gQM0wUAADwACAD2CArrBQAAPQALAPkLBxMGAAA+AAgA9gkKOgYAAD8ADAD0DAxnBgAAQAAOAPQODK8GAABBAA4A9A4MAwcAAEIADgD0",
"DgxXBwAAQwAOAPQODKsHAABEAA4A9A4M/wcAAEUADQD0DQxTCAAARgAMAPQNDKEIAABHAA4A9A4M7wgAAEgADgD0DgxDCQAASQAEAPQEDJcJAABKAA0A9A0MrwkAAEsADgD0Dgz9CQAATAANAPQODFEKAABNABAA",
"9BAMpQoAAE4ADgD0DgwFCwAATwAOAPQODFkLAABQAA0A9A4MrQsAAFEADwD0DwwBDAAAUgAOAPQODFsMAABTAA4A9A4MrwwAAFQADQD0DQwDDQAAVQAOAPQODFENAABWABEA9BEMpQ0AAFcAFAD0FAwLDgAAWAAO",
"APQODIMOAABZAA4A9A4M1w4AAFoADgD0DgwrDwAAWwAFAPQFDH8PAABcAAkA9AkMnQ8AAF0ABQD0BQzTDwAAXwAOAAAOAvEPAABgAAQA8AQQ/w8AAGEADAD2DAofEAAAYgALAPMLDVsQAABjAAwA9gwKoxAAAGQA",
"CwDzCw3fEAAAZQAMAPYMCicRAABmAAcA8wcNYxEAAGcADAD2DA6REQAAaAALAPMLDeURAABpAAQA8wQNLRIAAGoABPzzCBFHEgAAawALAPMLDYsSAABsAAYA8wYN0xIAAG0AEQD2EQr6EgAAbgAMAPYMCk8TAABv",
"AAwA9gwKixMAAHAACwD2Cw7HEwAAcQALAPYLDhQUAAByAAkA9gkKYRQAAHMADAD2DAqOFAAAdAAHAPMHDcoUAAB1AAwA9gwK+BQAAHYADQD2Dgo0FQAAdwASAPYSCnoVAAB4AAwA9gwK1BUAAHkADAD2DA4QFgAA",
"egAMAPYMCmQWAAB7AAUA9AUMoBYAAHwABADyBBC+FgAAfQAFAPQFDN4WAAB+AAcA+QcH/BYAAOEADADyDA4VFwAA6QALAPILDmkXAADtAAQA8gQOthcAAPMADADyDA7SFwAA+gAMAPIMDiYYAADBAA4A8A4QehgA",
"AMkADQDwDRDqGAAAzQAEAPAEEFIZAADTAA4A8A4QchkAANoADgDwDhDiGQAA8QAMAPIMDlIaAADRAA4A8A4QphoAAPwADADzDA0WGwAA3AAOAPEOD2QbAAC/AAsA9AsMzRsAAKEABAD0BAwPHAAAsAAHAPQHDCcc",
"AAAmIAoA/goCURwAABMgDAD6DAZbHAAAFCAOAPoOBn8cAACsIA4A9A4MqRwAAA/zD/MP8w/zD/MP8w/zD/MO4wAAD/MP8w/4/w/4/w/4/wAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAP/EA/0AAAK+QB/0A",
"D///////4A///////+AAC/gAf7AAAA/0AM9wAAA/8AD/MAB///7v//9gf///////YAP/EA/0AAAH/AA/8AAAC/cAj7AAAAAAB/wAAAAAAH/AAAAH7/////oD///////4b9AH/ACPtv0Af8AAAG/QB/wAAAP/////",
"/6AH7/////+AAAB/wAj7AAAH/ACPtv0Af8AI+0///////4B+/////6AAAAf8AAAAAAB/wAAABN/8IAAAHEAO//+wAALvQC+wD/AAX/4gL7AP8Af/0gAP///Ar/sAAATf/Dz/gAAAAAAD7/e//lAAAF/+Of//8gAH",
"/9EM8Qn1AJ/7AAzxCfUA34AACf//8gDFAAABv/5QAH7////5AAAD//////9gAAf8AAAAv4AAB/wAAAAAAAAG/mAAAAAAAAr//mAAARAAH/r//WA/8AAf8hn//Y/wAB/yABn///EAH/IAABn//3AO////////8QPf",
"/////TOxD/MP8w/zAAAAAAAAAAAAAAAAAAAAAAAAA98g7/If9AH/EB/xAf8QH/EB/xAf8QH/QA7/ID3yD9QA//ED/zAP8wD/MA/zAP8wD/MA/zA/8w//EP1AAA32AABy32RQT////QTP//6gAN//YACP+/8gAaYL",
"UAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAG/QAABv0AC////zv///8wBv0AAAb9AAAAAAAAAAAAAf8h/yH+AdMA////8A////8AAAAAAAAAAAAAAAAAAAAAAAAB/yH/IAAAADwAAAAe0AAADfoAAAv8AAAI/hAABv",
"8wAAT/UAAC73AAAd+gAAC/wAAADuEAAADSAAAAACz/////wwDP//////0A/zAAAK//EP8wABz//xD/MALv+v8Q/zBP/3L/EP82//QC/xD/v/4wAv8Q///RAAL/EP/7AAAC/xDP//////0ALP/////TAAC/8gCf/y",
"Bv//JP+/8kVB/yAAH/IAAf8gAB/yAAH/IAAf8gAB/yAAH/ID3/////0wDf//////4A/zAAAAL/EAAAAAAC/xAAAAAAAv8QLP/////+AN//////0wD/MAAAAAAA/zAAAAAAAP8wAAAAAAD///////8Q////////ED",
"3////+gADv//////UB/yAAAAv4AAAAAAAL+AAAAAAAC/gAAP/////3AAD//////QAAAAAAA/8AAAAAAAP/Af8gAAAD/wDv//////0APf/////CAAAAAJ/wAAAAC//wAAABz//wAAAt/8/wAAPv+D/wAE//UD/wBv",
"/jAD/wDv//////zv//////wAAAAD/wAAAAAD/wAAAAAD/wAP///////xD///////8Q/zAAAAAAAP8wAAAAAAD/MAAAAAAA///////TAP///////gAAAAAAAv8QAAAAAAL/EP8wAAAC/xDf//////4APf/////TAD",
"z/////IADf/////yAA/zAAAAAAAP8wAAAAAAD/MAAAAAAA///////TAP///////gD/MAAAAv8Q/zAAAAL/EP8wAAAC/xDf//////4APP/////TD/////1A//////8QAAAAD/MAAAAA/zAAAAAP8wAAAAD/MAAAAA",
"/zAAAAAP8wAAAAD/MAAAAA/zAAAAAP8wAAAAD/MDz/////0wDf//////4A/zAAAAL/EP8wAAAC/xD/MAAAAv8Q3//////+AO///////wD/MAAAAv8Q/zAAAAL/EP8wAAAC/xDf//////4APP/////TAD3/////wg",
"Dv//////wB/yAAAAP/Af8gAAAD/wH/IAAAA/8A7///////AD3//////wAAAAAAA/8AAAAAAAP/AAAAAAAD/wDv//////wAPf/////CAf8h/yAAAAAAAAAAAAAAAAH/If8i/xL/EAAAAAAAAAAAAABVAv8S/xL9As",
"IAAAAZMAAH/zAF7/0Tz/5wDv+RAA7/kQADz/9wAAXf/hAAB/8wAAAZMP/////gD/////4AAAAAAAAP/////gD/////4AAAAAAAAAAAAAAAALIAAAAP+RAAAM//cAAAXv/lAAAH//IAAH//IAXv/VAM/+cAAP+RAA",
"ALIAAAB//////UB///////AAAAAAH/IAAAAAH/IAAAAAH/IAG/////AAn////UAAv4AAAAAAAAAAAAAAAAAAAAAAv4AAAAAAv4AAAAADz/////0wDf//////0A/zAAAAL/EP8xv/sS/xD/Ov//ov8Q/z3QDeL/EP",
"890A3i/xD/Ov////8Q/zG/////EP8wAAAAAADf//////8QPP//////ECz/////1ADP//////8A/zAAAAD/MP8wAAAA/zD/MAAAAP8w/zAAAAD/MP///////zD///////8w/zAAAAD/MP8wAAAA/zD/MAAAAP8w/z",
"AAAAD/MP//////oAD///////gA/0AAAAj7AP9AAAAI/AD/QAAACPsA///////6AP///////xD/QAAAAP8w/0AAAAD/QP9AAAAA/zD///////8Q///////lADz//////yDf//////8g/zAAAAAAAP8wAAAAAAD/MA",
"AAAAAA/zAAAAAAAP8wAAAAAAD/MAAAAAAA/zAAAAAAAP8wAAAAAADf//////8gPf//////IP//////1AD///////8A/zAAAAD/MP8wAAAA/zD/MAAAAP8w/zAAAAD/MP8wAAAA/zD/MAAAAP8w/zAAAAD/MP8wAA",
"AA/zD///////8A///////UAP//////8w///////zD/QAAAAAAP9AAAAAAA/0AAAAAAD/////9wAP/////3AA/0AAAAAAD/QAAAAAAP9AAAAAAA///////zD///////MP//////8w///////zD/QAAAAAAP9AAAAA",
"AA/0AAAAAAD/////9wAP/////3AA/0AAAAAAD/QAAAAAAP9AAAAAAA/0AAAAAAD/QAAAAAADz/////1ADf//////8A/zAAAAH/IP8wAAAAAAD/MAAAAAAA/zAADf//MP8wAA3//zD/MAAAAf8w/zAAAAH/MP8wAA",
"AB/yDf//////4APf/////UAP8wAAAAz3D/MAAAAM9w/zAAAADPcP8wAAAAz3D/MAAAAM9w////////cP///////3D/MAAAAM9w/zAAAADPcP8wAAAAz3D/MAAAAM9w/zAAAADPcP8w/zD/MP8w/zD/MP8w/zD/MP",
"8w/zD/MAAAAAAP9QAAAAAA/1AAAAAAD/UAAAAAAP9QAAAAAA/1AAAAAAD/UAAAAAAP9QAAAAAA/1/1AAAAD/XvUAAAAP9L///////xHP/////lAP8wAAAv+wD/MAAB3+EA/zAADP8gAP8wAK/0AAD/MAf/YAAA//",
"//+QAAAP////kAAAD/MAf/YAAA/zAAn/QAAP8wAAz/IAD/MAAB3+EA/zAAAC/7AP8wAAAAAAD/MAAAAAAA/zAAAAAAAP8wAAAAAAD/MAAAAAAA/zAAAAAAAP8wAAAAAAD/MAAAAAAA/zAAAAAAAP8wAAAAAAD///",
"////8w////////MP/AAAAAL/wA//oAAAHv/AD//3AADP/8AP+/9QCv/PwA/zv/N/9o/AD/MM/v+Qj8AP8wHv+wCPwA/zAD/QAI/AD/MABCAAj8AP8wAAAACPwA/zAAAAAI/AD/MAAAAAj8AP/AAAAB/zD/+gAAAf",
"8w//+AAAH/MP+/9gAB/zD/Ov9AAf8w/zDP8gH/MP8wHv4R/zD/MAL/wf8w/zAAT/v/MP8wAAb//zD/MAAAj/8w/zAAAAr/MD3/////1ADf//////4B/yAAAAH/If8gAAAB/yH/IAAAAf8h/yAAAAH/If8gAAAB/y",
"H/IAAAAf8h/yAAAAH/If8gAAAB/yDf//////4APf/////UAP//////1AD///////4A/zAAAAH/IP8wAAAB/zD/MAAAAf8w/zAAAAH/IP///////gD//////9QA/zAAAAAAAP8wAAAAAAD/MAAAAAAA/zAAAAAAAD",
"3/////0wAN///////gAf8gAAAB/yAf8gAAAB/yAf8gAAAB/yAf8gAAAB/yAf8gAAAB/yAf8gAAAB/yAf8gAAAB/yAf8gAAAB/yAN////////oD3///////of//////0wH///////4B/yAAAAH/If8gAAAB/yH/IA",
"AAAf8h/yAAAAH/If///////gH//////9QB/yAAb/kAAf8gAAf/cAH/IAAAn/UB/yAAAAv/EE3/////1ADv//////4C/xAAAAL/Ev8QAAAAAAL/EAAAAAAA7//////TAE3//////gAAAAAAAv8QAAAAAAL/Ev8QAA",
"AC/xD///////4ATf/////TCv//////+a///////5AAAK+QAAAAAAr5AAAAAACvkAAAAAAK+QAAAAAAr5AAAAAACvkAAAAAAK+QAAAAAAr5AAAAAACvkAAAAAAK+QAAAf8gAAAB/yH/IAAAAf8h/yAAAAH/If8gAA",
"AB/yH/IAAAAf8h/yAAAAH/If8gAAAB/yH/IAAAAf8h/yAAAAH/If8gAAAB/yDf//////4APf/////UAv9wAAAAAC/3CP8QAAAAC/0ADvoAAAAF/0AAX/QAAADfsAAAz9AAAH/yAAAC/2AAH/gAAAAJ/xAK/gAAAA",
"Ae+QP/UAAAAABv89+wAAAAAADP7/IAAAAAAAP/+QAAAAAAAAr+EAAAA/8gAAT/QAAC/yDfgAAK/6AACP0Af+AAH//wAA73AB/0AG//9gBP8QAL+gDPmvwAr7AABf8C/zT/If9QAAD/aP0A74b+AAAAr873AI/s+Q",
"AAAE//8QAv//MAAAAO/7AADP/QAAAACP9QAAb/cAAAAAL/AAAB/xAAAv+gAAAM/gBv+AAAv/MACf9QCP9QAAC/82/4AAAADf7/oAAAAAHv/AAAAAAB7/wAAAAADf7/oAAAAL/zb/gAAAn/UAj/UABv+AAAv/MC/6",
"AAAA3+Bf9QAAAD/3Cf8gAAHvsADf0QAM/hAAL/sAn/MAAAX/hv9wAAAAn//7AAAAAAz/4QAAAAAC/0AAAAAAAP8wAAAAAAD/MAAAAAAA/zAAAAAAAP8wAAAv///////xL///////8QAAAAAL/+AAAAAB3/wQAAAA",
"Pv+gAAAABf/3AAAAAI//UAAAAAr/4wAAAAHP/BAAAAAe/6AAAAAAL///////8S////////Ef/zH/8x/yAf8gH/IB/yAf8gH/IB/yAf8gH/8x//PSAAAADtEAAAC/wAAAAd+gAAAC/3AAAAT/UAAABv8wAAAJ/hAA",
"AAv8AAAADfoAAAAu0AAAADwv/yL/8gH/IB/yAf8gH/IB/yAf8gH/IB/yL/8i//If///////wH///////8F/gH/MM9wAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAH/////sQH/////+gAAAAAF/gAAAAAF/gH///",
"///gH//////gH/EAAF/gH/EAAF/gDv/////gA9/////gH/IAAAAB/yAAAAAf8gAAAAH/////sR//////sf8gAAT+H/IAAE/x/yAABP8f8gAAT/H/IAAE/x/yAABP4f/////7H/////sQA9/////QDv/////QL/EA",
"AAAAL/EAAAAAL/EAAAAAL/EAAAAAL/EAAAAAL/EAAAAADv/////gA9/////gAAAAAN9gAAAADfYAAAAA32Cf////9m//////afoAAA32n6AAAN9p+gAADfafoAAA32n6AAAN9p+gAADfZv/////2Cf////9gA9//",
"//sQDv////+gL/EAAF/QL/EAAF/gL//////gL//////gL/EAAAAAL/EAAAAADv/////gA9/////gA9//8O///x/yAAH///8f///x/yAAH/IAAf8gAB/yAAH/IAAf8gAB/yAAH/IAAAXv///6AB//////cE/gAACP",
"oE/gAACPsE/gAACPsE/gAACPsE/gAACPsE/gAACPsB//////sAXv////sAAAAACPsAAAAACPoACv////cACv///6AB/yAAAAAf8gAAAAH/IAAAAB/////7Ef/////7H/IAAE/h/yAABP8f8gAAT/H/IAAE/x/yAA",
"BP8f8gAAT/H/IAAE/x/yAABP8B/xH/EAAB3RH/Ef8R/xH/Ef8R/xH/Ef8R/xAAAN9gAADfYAAAAAAAAEUgAADfYAAA32AAAN9gAADfYAAA32AAAN9gAADfYAAA32AAAN9gAADfYAAA32L///9C///oAf8gAAAAH/",
"IAAAAB/yAAAAAf8gAAvaH/IADP8x/yAL/0Af8gr/UAH///9gAB////QAAf8gr/MAH/IAz+IB/yAB39Ef8gAB77Af8gAf8gAf8gAf8gAf8gAf8gAf8gAf8gAf8gAf8gAf8gAO//MD3/Mf///////+cAH/////////",
"QB/yAA71AAv3Af8gAO9QAL9wH/IADvUAC/cB/yAA71AAv3Af8gAO9QAL9wH/IADvUAC/cB/yAA71AAv3Af8gAO9QAL9wH/////sQH/////+wH/IAAE/gH/IAAE/wH/IAAE/wH/IAAE/wH/IAAE/wH/IAAE/wH/IA",
"AE/wH/IAAE/wA9////sQDv////+gL/EAAF/QL/EAAF/gL/EAAF/gL/EAAF/gL/EAAF/gL/EAAF/QDv////+gA9////sQH/////sR//////sf8gAAT+H/IAAE/x/yAABP8f8gAAT/H/IAAE/x/yAABP4f/////7H/",
"////sR/yAAAAAf8gAAAAH/IAAAAB/yAAAAAJ/////2b/////9q+QAADfavkAAA32r5AAAN9q+QAADfavkAAA32r5AAAN9m//////YJ/////2AAAAAN9gAAAADfYAAAAA32AAAAAN9gPf//+w7///+x/xAAAB/xAA",
"AB/xAAAB/xAAAB/xAAAB/xAAAB/xAAAB/xAAAATf///6AA7/////gC/wAABvwC/wAAAAAA/////7EATf////kAAAAABv0C/wAABv0A7/////kAPf///7EB/yAAH/IAAf8gAB////H///8f8gAB/yAAH/IAAf8gAB",
"/yAAH/IAAO///wPf//Af8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+AO/////6AD3///+xBf8wAAAJ/hDfsAAAL/cAT/QAAK/QAAv8AAP/UAAD/1AL/AAAAK/QT/QAAAAv9s",
"+wAAAACf//IAAAAAH/+gAAAAAAf/EAAAP/IABf9gAB/0DfgADP/QAH/gB/4AP//1AN+AAf9Qr+38A/8gAK/B/4b/OfwAAE/6/xDvvvYAAA7/+gCP//EAAAj/9AAf/6AAAAH/0AAK/0AAAAC/YAAD/gAAL/oAAN/g",
"Bv9wC/8wAJ/1n/UAAAv//3AAAAHf+gAAAALv/AAAAA3//5AAAK/0j/YAB/9gC/8wL/kAAN/gT/AAAI+wT/AAAI+wT/AAAI+wT/AAAI+wT/AAAI+wT/AAAI+wT/AAAI+wT/AAAI+wH/////+wBe////+wAAAAAI+w",
"AAAAAI+wAK////+AAK////oAH//////wH//////wAAAALf/AAAAE7/sAAAB//4AAAAr/9QAAAc/9IAAADv+xAAAAH//////wH//////wAb9gv/YO9xDvUC/1CfwQn+IA71AO9QDvcQv/YCz2H/If8h/yH/If8h/y",
"H/If8h/yH/If8h/yH/If8h/yH/Iv0wL/4AT/EB/yAf9QCv0Az9Af8wH/IE/xL/4C/TB/1gAZ///ZICjuYAAAAAAAAAAAAAAAAAAAAAAH/AAAAAAL+AAAAAAP9AAAAAAAAAAAH/////sQH/////+gAAAAAF/gAAAA",
"AF/gH//////gH//////gH/EAAF/gH/EAAF/gDv/////gA9/////gAAAv8QAAAAf9AAAAAL+QAAAAAAAAAAPf///7EO/////6L/EAAF/S/xAABf4v/////+L//////i/xAAAAAv8QAAAADv/////gPf////4I+wz3",
"D/MAAB/xH/Ef8R/xH/Ef8R/xH/Ef8R/xAAAL+AAAAAAP9AAAAAA/8AAAAAAAAAAAA9////sQDv////+gL/EAAF/QL/EAAF/gL/EAAF/gL/EAAF/gL/EAAF/gL/EAAF/QDv////+gA9////sQAAAL+AAAAAAP9AAA",
"AAA/8AAAAAAAAAAAH/IAAF/gH/IAAF/gH/IAAF/gH/IAAF/gH/IAAF/gH/IAAF/gH/IAAF/gH/IAAF/gDv////+gA9////sQAAAAj8AAAAAAAM9wAAAAAAD/MAAAAAAAAAAAAALP/////UAM///////wD/MAAAAP",
"8w/zAAAAD/MP8wAAAA/zD/MAAAAP8w////////MP///////zD/MAAAAP8w/zAAAAD/MP8wAAAA/zD/MAAAAP8wAAAf8gAAAAAF/gAAAAAAn6AAAAAAAAAAAAD///////MP//////8w/0AAAAAAD/QAAAAAAP9AAA",
"AAAA//////cAD/////9wAP9AAAAAAA/0AAAAAAD/QAAAAAAP//////8w///////zC/gP9E/wAAAP8w/zD/MP8w/zD/MP8w/zD/MP8w/zD/MAAACfsAAAAAAA32AAAAAAAf8gAAAAAAAAAAAAA9/////9QA3/////",
"/+Af8gAAAB/yH/IAAAAf8h/yAAAAH/If8gAAAB/yH/IAAAAf8h/yAAAAH/If8gAAAB/yH/IAAAAf8g3//////+AD3/////1AAAAAn7AAAAAAAN9gAAAAAAH/IAAAAAAAAAAAAB/yAAAAH/If8gAAAB/yH/IAAAAf",
"8h/yAAAAH/If8gAAAB/yH/IAAAAf8h/yAAAAH/If8gAAAB/yH/IAAAAf8h/yAAAAH/IN///////gA9/////9QAAM+zAAAAAP//7jAAADBK/SAAAAAAAAAB/////7EB//////sB/yAABP4B/yAABP8B/yAABP8B/y",
"AABP8B/yAABP8B/yAABP8B/yAABP8B/yAABP8AAAz7QAAAAAAO//7kAAAAAwOv0gAAAAAAAAAAAP/AAAAB/zD/+gAAAf8w//+AAAH/MP+/9gAB/zD/Ov9AAf8w/zDP8gH/MP8wHv4R/zD/MAL/wf8w/zAAT/v/MP",
"8wAAb//zD/MAAAj/8w/zAAAAr/MAB/yPsAAAB/yPsAAAAAAAAAAf8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+Af8gAAX+AO/////6AD3///+xAAAF/m/QAAAABf5v0AAAAAAAAAAAAf",
"8gAAAB/yH/IAAAAf8h/yAAAAH/If8gAAAB/yH/IAAAAf8h/yAAAAH/If8gAAAB/yH/IAAAAf8h/yAAAAH/If8gAAAB/yDf//////4APf/////UAAAAAP8wAAAAD/MAAAAAAAAAAAAP8wAAAAD/IAr////gCP///9",
"MAr4AAAAAK+AAAAACvgAAAAAj//////wr/////8f8h/yAAAe4R/yH/If8h/yH/If8h/yH/IE3/sQ///6P6AP4/oA/h///7BN/7EAAAAAAAAAAAAAAAAAAAAAAAAAAAAf8v8/9B/y/z/0H//////xH//////xAAAA",
"AAAAAAAAAAAAAAAAAAAAAAAAAAAAH///////8B////////AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAABv/////sACv/////7AAz3AAAAAAb//////wAG//////8AAAz3AAAAAAAM9wAAAAAG//////8ABv",
"//////AAAM9wAAAAAACv/////7AAG/////+wBQ9zAGElAAAgAAYAAAYAAAAAACEABADyBA4AAAAAIgAHAPIHDhwAAAAjAA8A8g8OTQAAACQADwDwDxK2AAAAJQASAPISDj0BAAAmABIA8hIOuwEAACcABADyBA45",
"AgAAKAAFAPIFDlUCAAApAAUA8gUOeAIAACoACQDyCg6bAgAAKwAIAPcJCeECAAAsAAQA/gQFCgMAAC0ACgD5CgcUAwAALgAEAP4EAjcDAAAvAAoA8goOOwMAADAAEADyEA6BAwAAMQAHAPIHDvEDAAAyABAA8hAO",
"IgQAADMAEADyEA6SBAAANAAOAPIODgIFAAA1ABAA8hAOZAUAADYAEADyEA7UBQAANwANAPINDkQGAAA4ABAA8hAOnwYAADkAEADyEA4PBwAAOgAEAPUEC38HAAA7AAQA9QQOlQcAADwACQD1CQuxBwAAPQAMAPcM",
"CeMHAAA+AAkA9QoLGQgAAD8ADQDyDQ5QCAAAQAAQAPIQDqsIAABBABAA8hAOGwkAAEIAEADyEA6LCQAAQwAQAPIQDvsJAABEABAA8hAOawoAAEUADwDyDw7bCgAARgAOAPIODkQLAABHABAA8hAOpgsAAEgAEADy",
"EA4WDAAASQAEAPIEDoYMAABKAA8A8g8OogwAAEsADwDyDw4LDQAATAAPAPIPDnQNAABNABIA8hIO3Q0AAE4AEADyEA5bDgAATwAQAPIQDssOAABQAA8A8g8OOw8AAFEAEQDyEQ6kDwAAUgAQAPIQDhsQAABTABAA",
"8hAOixAAAFQADgDyDw77EAAAVQAQAPIQDmQRAABWABMA8hMO1BEAAFcAFgDyFg5ZEgAAWAAPAPIPDvMSAABZAA8A8hAOXBMAAFoAEADyEA7MEwAAWwAFAPIFDjwUAABcAAoA8goOXxQAAF0ABQDyBQ6lFAAAXwAQ",
"AAAQAsgUAABgAAQA7gUS2BQAAGEADQD1DQsFFQAAYgANAPEND00VAABjAA0A9Q0LrxUAAGQADQDxDQ/3FQAAZQANAPUNC1kWAABmAAgA8QgPoRYAAGcADQD1DRDdFgAAaAANAPEND0UXAABpAAQA8QQPpxcAAGoA",
"BfzxCRPFFwAAawAMAPENDxsYAABsAAcA8QcPfRgAAG0AEwD1EwuyGAAAbgANAPUNCxsZAABvAA0A9Q0LYxkAAHAADQD1DQ+rGQAAcQANAPUNDw0aAAByAAoA9QoLbxoAAHMADQD1DQumGgAAdAAIAPEID+4aAAB1",
"AA0A9Q0LKhsAAHYADwD1DwtyGwAAdwAUAPUUC8UbAAB4AA0A9Q0LMxwAAHkADQD1DRB7HAAAegANAPUNC+McAAB7AAUA8gUOKx0AAHwABADwBBJOHQAAfQAFAPIGDnIdAAB+AAgA+QgHnB0AAOEADgDwDhC4HQAA",
"6QAMAPANECgeAADtAAQA8AUQkB4AAPMADQDwDRC4HgAA+gANAPANECAfAADBABAA7hASiB8AAMkADwDuDxIYIAAAzQAEAO4FEp8gAADTABAA7hASzCAAANoAEADuEBJcIQAA8QANAPANEOwhAADRABAA7hASVCIA",
"APwADQDwDRDkIgAA3AAQAO4QEkwjAAC/AA0A8g0O3CMAAKEABADyBA43JAAAsAAIAPMIDVMkAAAmIAsA/gsChyQAABMgDQD5DQeSJAAAFCAQAPkQB8AkAACsIA8A8g8O+CQAAA75DvkO+Q75DvkO+Q75DvkO+Q34",
"AAAAAA75DvkO+t+g7636DvrfoAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAJ/gAL/AAAAO+QAf9wAAA/9ABv8QDf///////2Df///////2AAT/MAf/AAAAj+AAr9AAAAv6AA75AAAA/8",
"dC/2AAb////////Qb////////QAP+AAv9QAABP8wB/8QAACf4ADPsAAAAAAA36AAAAAAAA36AAAABN//////sgH////////AX/IA36AE/xX/IA36AE/zX/IA36AAAAX/IA36AAAAH///////wgBN///////QAAAA",
"36AE/yAAAA36AE/zX/IA36AE/zT/IA36AE/yHv///////QA9//////wgAAAA36AAAAAAAA36AAAAAb/+gAAAAE4AC///9gAABv8AD/AF+wAAj/8AH/AF/AAK/+MAD/AF+wHP/SAADP//9y3/wQAAAb/+g+/6AAAA",
"AAAAX/+I7/sQAAAH//Zf///AAACf/0CvYA/xAAv/4wC/YA/yAI/9EACvYA/xAJ+wAABv///AAJkAAAAI7/sgADz/////sQAAAO//////+wAAA////////wAABP8wAAAH/wAABP8wAAAAAAAAAv+RAAAAAAAACf//",
"kQAAAAAAD////6IA/4AAD/hu//+j/4AAD/gAfv///4AAD/gAAH7//+UAD/gAAAB+//+gCv///////9/QAb//////5wWgDvkO+Q75AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAGvoL/6D/xQ/3AP9wD/cA/3AP9wD/cA",
"/3AP9wD/xQv/oBv6D+gA//YI76AM+wDPsAz7AM+wDPsAz7AM+wDPsI76D/9g/oAAB/8AAAAH/wAADqv/jYBP////0Ez///+gAH//8QAB///6AAb/XP4QAFoCsQAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAB/2",
"AAAB/2AAr////xr////xAB/2AAAB/2AAAB/2AAAAAAAAAAAAAAAP+A/4D/cP8gxADv///+AO////4AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAP+A/4AAAAAD0AAAAB7QAAAAz9AAAAr/QAAAf/YAAAT/oAAALv",
"wAAADf4QAACv8wAAB/9gAABP+QAAAN/AAAAA7hAAAADTAAAAAACf/////+YACf///////0AN////////kA75AAAAn/+gDvkAABz//6AO+QAD7/jfoA75AF//UN+gDvkI/9IA36AO+r/7EADfoA7//4AAAN+gDv/1",
"AAAA36AN////////kAn///////9AAK//////5gAABP/gAu/+AN//4L///o/7n+AACf4AAJ/gAAn+AACf4AAJ/gAAn+AACf4AAJ/gAAn+AJ//////5gAI////////MA35AAAAAN+ADvkAAAAA36AAAAAAAADfoAAA",
"AAAAAN+gAK///////4AJ////////QA7//////+YADvkAAAAAAAAO+QAAAAAAAA75AAAAAAAADv///////6AO////////oACv/////6EACf//////+gAO+AAAAAf/AA/4AAAAB/8AAAAAAAAH/wAAAAAAAAf/AAAK",
"//////4AAAr//////1AAAAAAAAD/gAAAAAAAAP+AAAAAAAAA/4AP+AAAAAD/gAz///////8wAr//////5gAAAAAAr/MAAAAAHP/zAAAAAd//8wAAAD7///MAAAT//n/zAABv/9FP8wAI//sAT/MAn/+QAE/zAO//",
"//////Lv///////yAAAAAE/zAAAAAABP8wAAAAAAT/MAAAAAAE/zAA7///////+gDv///////6AO+QAAAAAAAA75AAAAAAAADvkAAAAAAAAO///////mAA7///////8wDv///////4AAAAAAAADfoAAAAAAAAN+g",
"DvkAAAAA36AN+QAAAADfgAj///////9AAJ//////5gAAr/////9wAAn//////3AADvkAAAAAAAAO+QAAAAAAAA75AAAAAAAADv//////5gAO////////MA7///////+ADvkAAAAA36AO+QAAAADfoA75AAAAAN+g",
"DvkAAAAA34AJ////////QACv/////+YA//////1AD///////IAAAAAAP9gAAAAAA/3AAAAAAD/cAAAAAAP9wAAAAAA/3AAAAAAD/cAAAAAAP9wAAAAAA/3AAAAAAD/cAAAAAAP9wAAAAAA/3AAAAAAD/cACv////",
"/+cACf///////1AO////////kA75AAAAAN+gDvkAAAAA36AO+QAAAADfkAr///////9gDP///////3AO+QAAAADfkA75AAAAAN+gDvkAAAAA36AO+QAAAADfkAn///////9AAK//////5wABr//////mAAr/////",
"//8wD/gAAAAA/3AP+AAAAAD/gA/4AAAAAP+AD/gAAAAA/4AP////////gAr///////+AAa///////4AAAAAAAAD/gAAAAAAAAP+AAAAAAAAA/3AN////////MAK//////+YAD/gP+A/4AAAAAAAAAAAAAAAAD/gP",
"+A/3D/cP9wAAAAAAAAAAAAAAAA7mD/cP9g/yDUAAAAArAAABn/EAB///AF7/+RDP/7IADv+AAAC//7MAAF3/+hAAB///AAABn/EAAAArAA7/////8Q7/////8Q7/////8QAAAAAAAA7/////8Q7/////8Q7/////",
"8QAAAAAAAAAAAAAAAAowAAAADvogAAAN//kQAACP//cAAAGv/+AAAAb/8QABr//QAI//5wAN//kQAA76IAAACjAAAABv/////9QG///////yAAAAAAD/YAAAAAAP9wAAAAAA/3AAAAAAD/cABd////9gAv/////y",
"AG/////VAAf/AAAAAAAAAAAAAAAAAAAAAAAAf/AAAAAAB/8AAAAAAK//////5wAJ////////QA75AAAAAN+QDvkAAAAA36AO+QXf+yDfoA75L///0N+gDvlfkA3x36AO+V+QDfHfoA75L/////+gDvkF3////6AO",
"+QAAAAAAAA75AAAAAAAACf///////6AAr///////oACf/////+gACf///////3AN////////sA75AAAAAM/ADvkAAAAAz8AO+QAAAADPwA75AAAAAM/ADv///////8AO////////wA7////////ADvkAAAAAz8AO",
"+QAAAADPwA75AAAAAM/ADvkAAAAAz8AO///////DAA7///////4ADv///////zAO+gAAAAT/QA76AAAABP9ADvoAAAAE/zAO////////IA7///////+QDv///////8AO+gAAAAC/wA76AAAAAL/ADv///////7AO",
"////////cA7//////+kAAa///////7AJ////////sA7///////+wD/kAAAAAAAAP+QAAAAAAAA/5AAAAAAAAD/kAAAAAAAAP+QAAAAAAAA/5AAAAAAAAD/kAAAAAAAAP+QAAAAAAAA7///////+wCf///////7AB",
"r///////sA7//////+gADv///////3AO////////sA75AAAAAM/ADvkAAAAAz8AO+QAAAADPwA75AAAAAM/ADvkAAAAAz8AO+QAAAADPwA75AAAAAM/ADvkAAAAAz8AO////////sA7///////9wDv//////6AAO",
"///////7AO///////7AO///////7AO+gAAAAAAAO+gAAAAAAAO+gAAAAAAAO//////sAAO//////sAAO//////sAAO+gAAAAAAAO+gAAAAAAAO///////7AO///////7AO///////7AO///////7Dv//////+w7/",
"//////sO+gAAAAAADvoAAAAAAA76AAAAAAAO//////sADv/////7AA7/////+wAO+gAAAAAADvoAAAAAAA76AAAAAAAO+gAAAAAADvoAAAAAAAGv/////+cACf///////1AO////////oA/5AAAAAM/AD/kAAAAA",
"AAAP+QAAAAAAAA/5AAAO///AD/kAAA7//8AP+QAADv//wA/5AAAAAM/AD/kAAAAAz8AO////////sAn///////9gAa//////6AAO+QAAAAB/8Q75AAAAAH/xDvkAAAAAf/EO+QAAAAB/8Q75AAAAAH/xDvkAAAAA",
"f/EO////////8Q7////////xDv////////EO+QAAAAB/8Q75AAAAAH/xDvkAAAAAf/EO+QAAAAB/8Q75AAAAAH/xDvkO+Q75DvkO+Q75DvkO+Q75DvkO+Q75DvkO+QAAAAAADPwAAAAAAADPwAAAAAAADPwAAAAA",
"AADPwAAAAAAADPwAAAAAAADPwAAAAAAADPwAAAAAAADPwAAAAAAADPwAAAAAAADPwO+QAAAADPwO////////sK////////YBr//////oAA75AAAADf8w75AAAAr/kA75AAAH/8AA75AAA//hAA75AAHv8gAA75AA",
"z/UAAA7////4AAAA7////4AAAA7/////UAAA75AAr/8gAA75AAC//hAA75AAAM/8AA75AAAB3/kA75AAAAHf8w75AAAAAAAA75AAAAAAAA75AAAAAAAA75AAAAAAAA75AAAAAAAA75AAAAAAAA75AAAAAAAA75AA",
"AAAAAA75AAAAAAAA75AAAAAAAA75AAAAAAAA7////////A7////////A7////////A//MAAAAAr/cA//4gAAAI//cA///QAABf//cA///7AAP///cA/5z/gB7/X/cA/5Hf99/3D/cA/5Au//+gD/cA/5AE//wAD/",
"cA/5AAb9EAD/cA/5AACCAAD/cA/5AAAAAAD/cA/5AAAAAAD/cA/5AAAAAAD/cA/5AAAAAAD/cA//MAAAAM/AD//hAAAAz8AP//wAAADPwA///6AAAM/AD/nP9wAAz8AP+R7/UADPwA/5A//yAM/AD/kAX/0Qz8AP",
"+QAI/7DPwA/5AACv+c/AD/kAAA3//8AP+QAAAe//wA/5AAAAP//AD/kAAAAG/8ABr//////nAAr///////9QDv///////6AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP",
"+AAAAADfsA/4AAAAAN+wDv///////6AK////////UAGv/////+gAD///////5wD////////1D////////6D/kAAAAAz8D/kAAAAAz8D/kAAAAAz8D/kAAAAAz8D////////6D////////1D///////5wD/kAAAAA",
"AAD/kAAAAAAAD/kAAAAAAAD/kAAAAAAAAa//////6AAAr///////9gAO////////oAD/gAAAAA37AA/4AAAAAN+wAP+AAAAADfsAD/gAAAAA37AA/4AAAAAN+wAP+AAAAADfsAD/gAAAAA37AA/4AAAAAN+wAO//",
"///////1Cv////////9QGv////////UP///////nAA////////9AD////////6AP+AAAAADPsA/4AAAAAM+wD/gAAAAAz7AP+AAAAADPsA////////+gD////////0AP///////nAA/4AAB//AAAD/gAAAf/wAAP",
"+AAAAI/7AA/4AAAACP+QAa//////5gAK////////QA////////+QD/cAAAAA76AP9wAAAAAAAA/3AAAAAAAAD///////5wAK////////UAGv//////+QAAAAAAAA76AP9wAAAADvoA////////+QCv///////1AB",
"r//////nAK////////8a////////8a////////8QAAAP+AAAAAAAAP+AAAAAAAAP+AAAAAAAAP+AAAAAAAAP+AAAAAAAAP+AAAAAAAAP+AAAAAAAAP+AAAAAAAAP+AAAAAAAAP+AAAAAAAAP+AAAAA/4AAAAAN+w",
"D/gAAAAA37AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AO////////oAr///////9QAa//////6AAf/QAAAAAAB/9wf/YAAAAA",
"Ae/QAO/gAAAAAJ/1AAX/gAAAAC/8AAAM/yAAAAv/MAAAP/oAAAT/oAAAAK/zAADf8QAAAAL/wABv9wAAAAAI/1AO/gAAAAAADv4I/1AAAAAAAG/5/8AAAAAAAADf//MAAAAAAAAE//oAAAAAAAAAC/8gAAAAL/gA",
"AAP/kAAAL/cM/QAACf/gAACP8gf/MAAO//QAAO/AAf+QAF//+gAE/2AAv+AAr/v/AAn/EABv9AH/pf9QD/sAAA/6Bv9A/7Bf9QAACv8M/gCf8b/wAAAF/3/4AE/3/6AAAADv//MADv//QAAAAJ//0AAI//4AAAAA",
"P/9wAAP/+QAAAAAO/yAAAN/zAAAAAAj8AAAAf9AAAB/+IAAACf+Af/0AAAf/0ACv+wAE/+IAAM/5Av/0AAAB7/fv9gAAAAP///kAAAAABf/7AAAAAABf/7AAAAAAP///kAAAAB7/jv9gAAAM/5A//zAACv+wAF/+",
"IAf/0AAAf/0B/+IAAACf+F/7AAAAAN/yCf9wAAAL/2AA3/QAAH/6AAA//iAE/+EAAAf/0C7/MAAAAL/6z/gAAAAAHv//wAAAAAAE//8gAAAAAACP9QAAAAAAAF/yAAAAAAAAX/IAAAAAAABf8gAAAAAAAF/yAAAA",
"AAAAX/IAAAAP////////oA////////+gD////////5AAAAAAAJ/6AAAAAAAb/3AAAAAAAt/0AAAAAABP/SAAAAAAB//BAAAAAACf+QAAAAAAHP9wAAAAAALf5AAAAAAAD////////6AP////////oA////////+g",
"D/+g//oP+AD/gA/4AP+AD/gA/4AP+AD/gA/4AP+AD/+g//rTAAAAAO4QAAAA78AAAABP+QAAAAf/YAAAAK/zAAAADf4QAAAC78AAAABP+QAAAAf/YAAAAK/zAAAADP0AAAAB7QAAAABND/+Q//kA75AO+QDvkA75",
"AO+QDvkA75AO+QDvkA75D/+Q//kP////////kA////////+QP/QA75AK/QAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAD//////CAP//////0AAAAAAF/yAAAAAAX/IP//////8g///////y",
"D///////IP9wAABf8g/3AAAF/yC///////IBr/////8gD/gAAAAAAP+AAAAAAA/4AAAAAAD/gAAAAAAP/////8IA///////QD/gAAAT/IP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE/zD/gAAAT/IP//",
"////4A//////wgABv/////8gv//////yD/cAAAAAAP9wAAAAAA/3AAAAAAD/cAAAAAAP9wAAAAAA/3AAAAAAD/cAAAAAAL//////8gG//////yAAAAAADfoAAAAAAN+gAAAAAA36AAAAAADfoAbv////+gT/////",
"/6CP8AAADfoJ/wAAAN+gn/AAAA36Cf8AAADfoJ/wAAAN+gn/AAAA36CP8AAADfoE//////+gBu/////6AAG/////sgC//////8AP9wAABf8Q/3AAAF/yD///////IP//////8g///////yD/cAAAAAAP9wAAAAAA",
"v//////yAb//////IAGv//wK///8D////A/4AAAP///8D////A/4AAAP+AAAD/gAAA/4AAAP+AAAD/gAAA/4AAAP+AAAD/gAAALP////oQDv/////6Av9AAACP4D/0AAAI/wP/QAAAj/A/9AAACP8D/0AAAI/wP/",
"QAAAj/Av9AAACP8A7//////wA8//////AAAAAACP8AAAAAAI/wAG/////+AAb/////oABv////oQD/gAAAAAAP+AAAAAAA/4AAAAAAD/gAAAAAAP/////8IA///////QD/gAAAT/IP+AAABP8w/4AAAE/zD/gAAA",
"T/MP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE/zAP9w/3D/cAAA/3D/cP9w/3D/cP9w/3D/cP9w/3D/cAAAr9AAAAr9AAAAr9AAAAeoAAAAr9AAAAr9AAAAr9AAAAr9AAAAr9AAAAr9AAAAr9AAAAr9AA",
"AAr9AAAAr9AAAAr9AAAAr8CP///7CP///1CP//5wAA/4AAAAAAD/gAAAAAAP+AAAAAAA/4AAACRAD/gAAE/+AP+AAD/+IA/4AD//MAD/gC7/QAAP////YAAA////4AAAD////7AAAP+ALv+QAA/4AC7/cAD/gAAu",
"/1AP+AAALv8AD/gAAP+AAA/4AAD/gAAP+AAA/4AAD/gAAP+AAA/4AAD/gAAP+AAA/4AAD/gAAL//0AG//QAP/////////DAA//////////4AD/gAAf9wAC/0AP+AAB/3AAL/UA/4AAH/cAAv9QD/gAAf9wAC/1AP",
"+AAB/3AAL/UA/4AAH/cAAv9QD/gAAf9wAC/1AP+AAB/3AAL/UA/4AAH/cAAv9QAP/////8IA///////QD/gAAAT/IP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE/zAB",
"v////7IAv//////QD/cAAAX/EP9wAABf8g/3AAAF/yD/cAAAX/IP9wAABf8g/3AAAF/yD/cAAAX/EL//////0AG/////wgAP/////8IA///////QD/gAAAT/IP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AA",
"AE/zD/gAAAT/IP//////4A//////wgD/gAAAAAAP+AAAAAAA/4AAAAAAD/gAAAAAAAfv////+QX//////5Cf4AAADvkK/gAAAO+Qr+AAAA75Cv4AAADvkK/gAAAO+Qr+AAAA75Cf4AAADvkF//////+QB+/////5",
"AAAAAADvkAAAAAAO+QAAAAAA75AAAAAADvkAAa////sL////+w/3AAAAD/cAAAAP9wAAAA/3AAAAD/cAAAAP9wAAAA/3AAAAD/cAAAAP9wAAAAG/////sgDP/////9AP9gAABv8R/2AAAAAAD/////+xAM//////",
"wAG//////wAAAAAAb/Ef9gAABv8Q3//////AAr////+xAA/4AAAP+AAAD/gAAA/4AAAP///8D////A/4AAAP+AAAD/gAAA/4AAAP+AAAD/gAAA/4AAAK///8Ab///A/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE/z",
"D/gAAAT/MP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8gv//////QAb/////CAF/4AAAABf+Az/EAAADf4AP/kAAAb/YACv8gAA79AAAv+wAI/1AAAJ/zAf/AAAAB/8Cf8wAAAAf/f/oAAAAADv//IAAAAABf/4AA",
"AAAAAN/hAAAAL/gAAG/5AABf9Qv+AADf/xAAv+AF/1AE//+AAf+QAO+wC///4Af/MACP8i/7j/cN/QAAL/mf9B/+P/cAAAz//9AJ/+/xAAAG//9gAv//sAAAAP//AAC//1AAAACf+QAAP/4AAAAAP/IAAAz5AAAf",
"/hAADf8wb/0AC/+AAI/7Cf+gAACv/P/AAAAAz//RAAAABP/2AAAAAe//4gAAAM/6/9AAAJ/6CP+gAG/8AAr/gB/+EAAN/zA/9AAACP8D/0AAAI/wP/QAAAj/A/9AAACP8D/0AAAI/wP/QAAAj/A/9AAACP8D/0AA",
"AI/wL/QAAAj/AO//////8ALP/////wAAAAAAj/AAAAAACP8ABf/////gAF/////6AAX////6EA///////zD///////MAAAAC7/8wAAAF//9wAAAI//5AAAAK//0gAAAt//sAAABO//gAAAAP//UAAAAA///////z",
"D///////MACO4H/+C/5wz7AM+wPvsJ/jCf9QHfsAz7AM+wC/5wf/4AjuD/gP+A/4D/gP+A/4D/gP+A/4D/gP+A/4D/gP+A/4D/gP+A/4D+YAD/9ACP+AAO+QAO+QAO/SAF/2AH/2AO/BAO+QAO+QCP+AD/9AD+YA",
"bukgAI///dYgFs/TAAAAAAAAAAAAAAAAAAAAAAAAAM+wAAAAAAH/YAAAAAAG/yAAAAAAAAAAAAAAAAAAAAAAD//////CAA///////QAAAAAABf8gAAAAAAX/IA///////yAP//////8gD///////IA/3AAAF/yAP",
"9wAABf8gC///////IAGv/////yAAAAn+AAAAAADvkAAAAAA/9QAAAAAAAAAAAAAAAAAAAAAb////+yAL//////wA/3AAAF/xD/cAAAX/IP//////8g///////yD///////IP9wAAAAAA/3AAAAAAC///////IBv/",
"////8gX/IK/gDvkAAAAAAAD/cA/3AP9wD/cA/3AP9wD/cA/3AP9wD/cA/3AAAAH/YAAAAABv8gAAAAAK/QAAAAAAAAAAAAAAAAAAAAAb////+yAL//////0A/3AAAF/xD/cAAAX/IP9wAABf8g/3AAAF/yD/cAAA",
"X/IP9wAABf8g/3AAAF/xC//////9ABv////8IAAAAf9wAAAAAG/yAAAAAAr9AAAAAAAAAAAAAAAAAAAAAP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE/zD/gAAAT/IL",
"//////0AG/////wgAAAAC/wAAAAAAAAP9wAAAAAAAF/zAAAAAAAAAAAAAAAAn//////oAAn///////9wDf///////7AO+QAAAADPwA75AAAAAM/ADvkAAAAAz8AO+QAAAADPwA7////////ADv///////8AO////",
"////wA75AAAAAM/ADvkAAAAAz8AO+QAAAADPwA75AAAAAM/AAAAAb/IAAAAAAAv9AAAAAAAA/4AAAAAAAAAAAAAADv//////+wDv//////+wDv//////+wDvoAAAAAAADvoAAAAAAADvoAAAAAAADv/////7AADv",
"/////7AADv/////7AADvoAAAAAAADvoAAAAAAADv//////+wDv//////+wDv//////+wCf4A36Av9QAAAA75AO+QDvkA75AO+QDvkA75AO+QDvkA75AO+QDvkA75AO+QAAAADfsAAAAAAAAf9gAAAAAAAG/yAAAA",
"AAAAAAAAAAABr//////nAAr///////9QDv///////6AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+wDv///////6AK////////UAGv/////+gA",
"AAAADfsAAAAAAAAf9gAAAAAAAG/yAAAAAAAAAAAAAAAP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+w",
"Dv///////6AK////////UAGv/////+gAAAf+kQAAAACv//3kAAADAWz9MAAAAAAAAAAAAAAAAAAA//////wgD//////9AP+AAABP8g/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE",
"/zD/gAAAT/MAAF7qMAEAAAAAf//91wAAAAAhBb/lAAAAAAAAAAAAAA//MAAAAM/AD//hAAAAz8AP//wAAADPwA///6AAAM/AD/nP9wAAz8AP+R7/UADPwA/5A//yAM/AD/kAX/0Qz8AP+QAI/7DPwA/5AACv+c/A",
"D/kAAA3//8AP+QAAAe//wA/5AAAAP//AD/kAAAAG/8AAAP98+wAAAA/3z7AAAAD/fPsAAAAAAAAAAAAAAAAAAAD/gAAAT/MP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AAAE/zD/gAAAT/MP+AAABP8w/4AA",
"AE/yC//////9ABv////8IAAADPuP8AAAAAAM+4/wAAAAAAz7j/AAAAAAAAAAAAAAD/gAAAAA37AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+wD/gAAAAA37AP+AAAAADfsA/4AAAAAN+w",
"D/gAAAAA37AP+AAAAADfsA7///////+gCv///////1ABr//////oAAAAAAP/QAAAAAA/9AAAAAAAAAAAAAAAAAAAAAAAA/9AAH7////zAE/////+AAn////8MACv0AAAAAAK/QAAAAAAr9AAAAAACf0AAAAAAE//",
"/////zB+//////MP+A/4AAAAAA/3D/gP+A/4D/gP+A/4D/gP+A/4A8/+kA7///cv8Ab7L/AG+w7///cDz/6QAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA/4j/H/YP+I/x/2D///////YP//////9g//////",
"/2AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA////////9wD////////3AP////////cAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAXf/////yAD///////yAH/wAAAAAAAI/wAAAAAAX///////",
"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",
"//cAAAAG+gAAAK/6AAAt+soABP5QugCPsQC6AO/////wAAAAugAAAAC6AAAAALoAT/////8U8gAAAABPIAAAAATyAAAAAE/////4AAAAAAXwAAAAAE8T8gAABfEL////+AAK////gAPyAAAAAE8gAAAABPIAAAAA",
"T/////gE8gAABfBPIAAATxPyAAAF8Qr////4AP///+QAAAAJwAAAAJ0AAAAJ0AAAAJ0AAAAJ0AAAAJ0AAAAJ0AAAAJ0ACv////gD8gAABfFPIAAATxPyAAAF8R/////+BPIAAAXxTyAAAE8T8gAABfAK////+AAL",
"////9wXxAAAG8F8QAABvBfEAAAbwC/////8AAAAABvAAAAAAbwAAAAAG8Bz////3AE8QAAAAAAAAAE8QXxAAAAAAAAAQXxXwWAAAAHUAPfUZ/UDvcADvcAAZ/UAAPfUAAHU////4AAAAAAAAAAA////4AAAAAAAA",
"AAA4AAAC/lAAAs+yAABu8QAF7xAs+yAv5QADgAAAn////SAAAADYAAAADYAAAADYAK///SAvMAAAAAAAAAAAAAAAA/MAAAAK////+APyAAAF8U8l7+NPFPLVB6TxTy1Qe08U8l7///FPIAAAAAPyAAAAAAr/////",
"EAr////4A/IAAAXxTyAAAE8U8gAABPFPIAAATxT/////8U8gAABPFPIAAATxTyAAAE8QP////+MD8wAAC7A/IAAAqwPzAAALsD/////8A/MAAATxPyAAAE8j8wAABPE/////+AAK/////xPyAAAAAE8gAAAABPIA",
"AAAATyAAAAAE8gAAAABPIAAAAAPyAAAAAAr/////EE/////4BPIAAAXxTyAAAE8U8gAABPFPIAAATxTyAAAE8U8gAABPFPIAAAXxT/////gAT/////VPIAAAAE8gAAAATyAAAABP////AE8gAAAATyAAAABPIAAA",
"AE/////1T/////VPIAAAAE8gAAAATyAAAABP////AE8gAAAATyAAAABPIAAAAE8gAAAACv////gD8gAABfFPIAAAAATyAAAAAE8gAI//FPIAAAXxTyAAAF8T8gAABfAK////+ABPIAAAH1TyAAAB9U8gAAAfVPIA",
"AAH1T/////9U8gAAAfVPIAAAH1TyAAAB9U8gAAAfUE8k8k8k8k8k8k8k8k8gAAAAAPYAAAAA9gAAAAD2AAAAAPYAAAAA9gAAAAD29wAAAPbXAAAA9V/////ATyAABfdPIAA/kE8gAesATyAM0ABP//8wAE8gDNAA",
"TyAB6wBPIAA/kE8gAAX3TyAAAAAE8gAAAABPIAAAAATyAAAAAE8gAAAABPIAAAAATyAAAAAE8gAAAABP/////xBPwAAAC/VP+gAAn/VPb3AG9vVPJ/VPgfVPIJ/6AfVPIAvAAfVPIAEQAfVPIAAAAfVPIAAAAfVP",
"wAAAXxT/sAAF8U9vkABfFPJvcAXxTyCPUF8U8gCvNfFPIAC+fxTyAADf8U8gAAHvEAr////3BPIAAAXwTxAAAF8U8QAABfFPEAAAXxTxAAAF8U8QAABfFPIAAAXwC/////cAT/////kE8gAABfFPIAAAXxTyAAAF",
"8U/////5BPIAAAAATyAAAAAE8gAAAABPIAAAAAAK////9wBPIAAAXwBPEAAAXxBPEAAAXxBPEAAAXxBPEAAAXxBPEAAAXxBPIAAAXwAL//////NP////+ATyAAAF8E8gAABfFPIAAAXwT/////gE8gAewABPIABf",
"cATyAACvME8gAADdAAv////3BPEAAAbwXxAAAAAE8QAAAAAL////9wAAAAAG8AAAAABvBfEAAAbwC/////cAv/////oAAMoAAAAAygAAAADKAAAAAMoAAAAAygAAAADKAAAAAMoAAAAAygAATxAAAF8U8QAABfFP",
"EAAAXxTxAAAF8U8QAABfFPEAAAXxTxAAAF8U8gAABfAL////9wBPYAAAAE9QrhAAAA3AAfkAAAfyAAfzAAH4AAANwACuAAAAP2BPUAAAAK4dwAAAAAH98gAAAAAH+QAAAF8gAE+QAA2g+AAK/wAD9AngAPn1AJ4A",
"P0BvHLAOgADaDLBvFfIAB/P1APe8AAAf7gAK72AAAL+QAD/xAAAF8wAA2gAAL6AAAvoAT4AB7AAAb1DNEAAAj74gAAAA32AAAACPviAAAG9QzRAAT4AB7AAvoAAC+gBvQAAAzQCuIACfIADcAF9QAAL6P5AAAAX/",
"wAAAAAnxAAAAAH8AAAAAB/AAAAAAfwAAAF//////AAAAAH/wAAAAn9IAAAG/wQAAAt+gAAAE73AAAAb/UAAABP4wAAAAX/////8AT/BPEE8QTxBPEE8QTxBPEE/wkAAADZAAAD9gAABPQAAAbzAAAI4gAACtEAAA",
"yQAAAYBf4AjgCOAI4AjgCOAI4AjgX+BP/////xB+A/MAAAAAAAAAAAAAAAAAAAAAAF////sAAAAB9AAAAB9V////9V8QAB9U8QAB9Qv///9QTxAAAATxAAAATxAAAAT///+wTyAAD1TxAAD2TxAAD2TxAAD2TyAA",
"D1T////AC////1TxAAAAXxAAAAXxAAAAXxAAAATxAAAAC////1AAAAB/AAAAB/AAAAB/A+////CrAAB/C7AAB/C7AAB/C7AAB/CrAAB/A+////AL///7BPEAAfRfEAAfVf////VfEAAABPEAAAAL////UAr/808g",
"AF8QAF//818QAF8QAF8QAF8QAF8QAF8QABz///kG8AAD8n8AAD838AAD838AAD828AAD8xz///8wAAAD8wAAAD8gL///kE8QAAAE8QAAAE8QAAAE////sE8gAA9U8QAA9k8QAA9k8QAA9k8QAA9k8QAA9l8QACgF",
"8V8V8V8V8V8V8QAA5wAAAAAAEAAA5wAA5wAA5wAA5wAA5wAA5wAA5wAA5wAA93//0k8QAAAE8QAAAE8QAAEE8QAd0U8QDOEE8QviAE//9AAE8QvRAE8QDNEE8QAM0V8QXxBfEF8QXxBfEF8QXxBPEAv8T//////3",
"BPIAXxAG8E8QBfEAXwTxAF8QBfBPEAXxAF8E8QBfEAXwTxAF8QBfAE////sE8gAA9U8QAA9k8QAA9k8QAA9k8QAA9k8QAA9gC///+wTxAAH0XxAAH1XxAAH1XxAAH1TxAAH0C///+wBP///7BPIAAPVPEAAPZPEA",
"APZPEAAPZPIAAPVP///8BPEAAABPEAAABPEAAABO////C6AAB/C6AAB/C6AAB/C6AAB/C6AAB/BO////AAAAB/AAAAB/AAAAB/AL//+U8QAAXxAABfEAAF8QAAXxAABfEAAAC///+gXwAALzXwAAAADP//+wAAAA",
"L0XxAAL0C///+wBfEABfEABfEABf//NfEABfEABfEABfEABPEAAL//NfEAAPVfEAAPVfEAAPVfEAAPVfEAAPVfEAAPVPEAAfQK///7B/IAAA2w6gAAbzBvIADbAA6wBvIABvMOoAAA238gAABf+QAAAA3yAAXyAB",
"/gAD9A+AB/9gCeAJ4A3N0A6QBPRPVvRPMADargD7rQAAj/kAn/gAAC/yAC/yAAAMwAAL0AAvoACvIF+Aj1AAn6+AAADPsAAADfwAAAr4+QAG9wf2A/oACvJ/AAA/N/AAA/N/AAA/N/AAA/N/AAA/N/AAA/NvAAA/",
"MM////MAAAA/MAAAA/IC///5AE////9gAABO9AAAf+QAAb/BAAPvgAAD/kAAAE////9gCPEfgC9AXzC6AE9AL0AfgAjxTxTxTxTxTxTxTxTxTxTxTxTxXlAb0AjgB/IA1wfxCOAb0F5Qn5EhF+wAAAAAAAAAAAAA",
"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",
"AAB5AAoA+AoLRA8AAHoACgD4Cgh7DwAAewAEAPYECqMPAAB8AAMA9AMOtw8AAH0ABAD2BArMDwAAfgAGAPsGBeAPAADhAAoA9AoM7w8AAOkACQDzCQ0rEAAA7QADAPQDDGYQAADzAAoA8woNeBAAAPoACgDzCg25",
"EAAAwQAMAPIMDvoQAADJAAsA8gsOThEAAM0AAwDyAw6bEQAA0wAMAPIMDrARAADaAAwA8gwOBBIAAPEACgD0CgxYEgAA0QAMAPIMDpQSAAD8AAoA9QoL6BIAANwADADzDA0fEwAAvwAJAPYKCm0TAAChAAMA9gMK",
"nxMAALAABgD2BgquEwAAJiAIAP4IAswTAAATIAoA+woF1BMAABQgDAD7DAXtEwAArCALAPYLCgsUAAA/U/U/U/U/U/U/UEE/U/Uvf2L39gAAAAAAAAAAAAAAAAAAAAAAAAAAAADoAG8QAF8gDLAv/////7L/////",
"+wA/UArQAAngAfYAj//e//9I//////QH8QDpAADLAE8wAAAAP0AAAAAD9AAAG/////wn//////iPAD9AAAjwA/QAAH/////8Ec/////3AAA/QA+QAAP0APmP/////3LP////wQAAP0AAAAAD9AAACf/BAAAbAD4A",
"twAD7gBeAKkAX+IAPgC3B/wQAAn/wa+gAAAAABz3b/0wAAPvQPMHsABf4gHyBtAC/BAA8wewAqAAAG/+MALf///6AACv////9AAL0AAAL2AArQAAAAAAC7pAAAAABPQGtQCKAE9AAHx70AT0AAAH/iA///////9g",
"n////+NXL1L1AAAAAAAAAAAAAAAACfI/oU8wTzBPME8wTzBPMD+hCfI/gBrxBfMF8wXzBfMF8wXzGvE/gABfMAJm9GGP//9QT/4wCPv2AGkLUAAAAAAAAAAAAAAAAAAAAMwAAMwAz//9z//9AMwAAMwAAAAAT0T0",
"TyOAL///Yv//9gAAAAAAAAAAAAAAT0T0AAAAYwAABPMAAC6QAAHbAAAM0QAAriAAB/QAAF9gAADoAAAAoAAAAAj////+QC//////wD9QAAG/4D9QAD674D9QB/cK4D9RvjAK4D+OsQAK4D/3AAAK4C//////wAj/",
"///+QACfoG/6T72kUNoADaAA2gANoADaAA2gANoJ/////kAv/////8AAAAAACuAAAAAACuAI/////8Af/////kA/UAAAAAA/UAAAAAA//////+A//////+AK////+wA//////1AAAAAAL2AAAAAAL2AAf////1AA",
"f////7AAAAAAC9AAAAAAC9A//////8AK/////jAAAAC/QAAADP9AAAHPv0AAHfZPQAHeME9ALcEAT0Df/////O/////8AAAAT0AAAABPQD//////4D//////4D9QAAAAAD9QAAAAAD/////+QD//////wAAAAAAK",
"4AAAAAAK4C//////wAn////+QAj////zAv////8wP1AAAAAD9QAAAAA//////kP//////D9QAAAK4/UAAACuL//////Aj////+T////7D/////UAAAAfcAAAAfcAAAAfcAAAAfcAAAAfcAAAAfcAAAAfcAAAAfcI",
"/////kAv/////9A/UAAACuA/UAAACtAf/////7AfUAAACsA/UAAACuA/UAAACuAv/////8AI/////kAJ/////TA//////7BPMAAAC8BPMAAAC8A//////8AJ/////8AAAAAAC8AAAAAAC8Av/////7AH/////TBP",
"RPQAAAAAAABPRPRPNPMAAAAAAAAVFPNPJJAAAEoAAq/AGP9wDvkQAO+RAACP9wAAKvwAAAOgL////xL////xL////xL////xAAAAAAAAAAAAKRAAAv9wAAKv5QAAPPgAA8+AKv5QL/cAApEAAJ////+An/////IA",
"AAAF8wAAAAXzAF7///IA7///kAD3AAAAAAAAAAAA9wAAAAD3AAAACP////5AL//////QP1AAAArgP1Lf+grgP1mgDzrgP1mgD0rgP1Lf///gP1AAAAAAL//////gCP/////gCP////5AH//////QP1AAAArgP1AA",
"AArgP1AAAArgP//////gP//////gP1AAAArgP1AAAArgP1AAAArgL/////sAL/////9gL1AAAA9wL1AAAA9wL/////9gL//////AL1AAAArgL1AAAArgL//////QL/////5ACP/////QL//////QP1AAAAAAP0AA",
"AAAAP0AAAAAAP0AAAAAAP0AAAAAAP1AAAAAAL//////QCP/////QP/////5AP//////QP1AAAArgP1AAAArgP1AAAArgP1AAAArgP1AAAArgP1AAAArgP//////QP/////5AP/////8D//////A/UAAAAAP1AAAA",
"AD////+AA/////gAP1AAAAAD9QAAAAA//////wP/////8D//////A//////wP1AAAAAD9QAAAAA/////gAP////4AD9QAAAAA/UAAAAAP1AAAAAD9QAAAAAI/////lAv/////9A/UAAAAAA/QAAAAAA/QAAP/9A/",
"QAAP/9A/QAAACtA/UAAACtAv/////8AI/////jA/UAAABvE/UAAABvE/UAAABvE/UAAABvE///////E///////E/UAAABvE/UAAABvE/UAAABvE/UAAABvE/U/U/U/U/U/U/U/U/U/UAAAAAbyAAAAAG8gAAAABv",
"IAAAAAbyAAAAAG8gAAAABvIAAAAAby+QAAAG8t//////FO////9wP1AAAL9D9QAAr2A/UACPgAP1AH+wAD///9AAA////QAAP1AH+wAD9QAI+AA/UAAK9gP1AAAL8z9QAAAAA/UAAAAAP1AAAAAD9QAAAAA/UAAA",
"AAP1AAAAAD9QAAAAA/UAAAAAP//////j//////4/4QAAAe8z/8AAAN/zP5+gAL+fM/R/gI908z9An6+QTzP0AL+wBPM/QAGxAE8z9AAAAATzP0AAAABPM/QAAAAE8z/hAAAK0D/8AAAK0D+foAAK0D9H+AAK0D9A",
"n2AK0D9AC/QK0D9AAN4q0D9AAC7b0D9AAAP/0D9AAABf0An////+QC//////wE9AAAAL0E9AAAAK0E9AAAAK0E9AAAAK0E9AAAAK0E9AAAAL0C//////wAn////+QD/////+M//////8P1AAAArT9AAAAK0/UAAA",
"CtP//////D/////+M/QAAAAAP0AAAAAD9AAAAAAJ/////kAC//////wAT0AAAAvQBPQAAACtAE9AAAAK0AT0AAAArQBPQAAACtAE9AAAAL0AL///////EJ//////8T/////+MD//////sD9AAAAK0D9AAAAK0D9A",
"AAAK0D//////sD/////+MD9AAH+AAD9AAAf4AD9AAAB/cAn////+QD//////wE8wAAAAAE8wAAAAAD/////9MAn/////sAAAAAALwAAAAAALwE//////sAr////9ML//////W//////1AAB/EAAAAAfxAAAAAH8Q",
"AAAAB/EAAAAAfxAAAAAH8QAAAAB/EAAAAAfxAABPQAAACtBPQAAACtBPQAAACtBPQAAACtBPQAAACtBPQAAACtBPQAAACtBPQAAAC9Av/////8AJ/////kA/gAAAAAb1CvIAAAAOwAH6AAAAjzAAf0AAAvkAAA3Q",
"AAvxAAAF9gBPcAAAAL4Q3QAAAAAvl/QAAAAACf+wAAAAAAHvIAAAX0AAC/MAAM0A6gAB/5AAL3AJ8AB/zwAI8QA/YA3E9QDbAADcA/YOsD9QAAjxnxCPGfAAAC+OoAL3+gAAAM/0AAz/QAAABv4AAH/gAAAAD5AA",
"AfgAAC/AAAB/cE+wAF+QAG+AP8AAAJ9+0QAAAL/iAAAAC/4gAAAJ9+0QAAb4A/sABPsABfkC/QAAB/dvYAAAL6AK8wAB3QAA3hAL8wAAP8CPcAAABvv7AAAAAK/hAAAAAC9gAAAAAB9gAAAAAB9gAAAAAB9gAABP",
"/////8BP/////7AAAAABygAAAAA+cAAAAAbkAAAAAKwQAAAALZAAAAAE5gAAAAA//////8BP/////8BP8k/yT0BPQE9AT0BPQE9AT/JP8qAAAADoAAAAX2AAAAfzAAAAriAAAAzRAAAB2wAAAC+QAAAE8gAAAGNP",
"8k/yBvIG8gbyBvIG8gbyT/JP8k//////0E//////0G8S9QAAAAAAAAAAAAAAAAAAAAAAAE////5QT////+AAAAAI8E/////wT/////BPMAAI8C/////wCf////BPQAAAAE9AAAAAT0AAAABP///+YE/////wT0AA",
"CPBPQAAI8E9AAAjwT0AACPBP////8E////5gCf////A/////8E8wAAAATzAAAABPMAAAAE8wAAAAP/////AJ////8AAAAA+QAAAA+QAAAA+S3///+Z////+a0AAA+a0AAA+a0AAA+a0AAA+Z////+S3///+QCf//",
"/lA/////4E8wAAjwT/////BP////8E8wAAAAP/////AJ////8An/+T//+U9AAE//+U//+U9AAE9AAE9AAE9AAE9AAE9AAAv///5AX////8BvEAAL0G8QAArQbxAACtBvEAAL0F/////QC////9AAAAAL0AD////A",
"AP///kBPQAAAAE9AAAAAT0AAAABP///+UE/////wT0AACPBPQAAI8E9AAAjwT0AACPBPQAAI8E9AAAjwTzTzAgTzTzTzTzTzTzTzTzAAANoAANoAAKgAANoAANoAANoAANoAANoAANoAANoAANoAANqv//ev/8FP",
"QAAABPQAAABPQAAERPQACfZPQAj3BPQH+QBP//sABP//4gBPQG/RBPQAb8BPQABvoE8wBPMATzAE8wBPMATzAE8wBPMAT0AD//EJ/xBP//////5QT///////4E9AAOoACfBPQADpAAjwT0AA6QAI8E9AAOkACPBP",
"QADpAAjwT0AA6QAI8E////5gT/////BPQAAI8E9AAAjwT0AACPBPQAAI8E9AAAjwT0AACPAJ///+UD/////gTzAACPBPMAAI8E8wAAjwTzAACPA/////4An///5QT////mBP////8E9AAAjwT0AACPBPQAAI8E9A",
"AAjwT/////BP///+YE9AAAAAT0AAAABPQAAAAC3///+K////+L0AAA+LwAAA+LwAAA+L0AAA+K////+C3///+AAAAA+AAAAA+AAAAA+ACf//8T////FPQAAATzAAAE8wAABPMAAATzAAAE8wAAAJ///+UD/////g",
"XzAAAAA////+QAr////QAAAACfBP////0Ar///5AT0AAT0AAT0AAT//5T//5T0AAT0AAT0AAT0AAP//5Cf/5T0AACPBPQAAI8E9AAAjwT0AACPBPQAAI8E9AAAjwP////+AJ///+YG9QAAA/cN0AAAzgBPYABfUA",
"C+AA7AAAP4B/MAAAnz+gAAAB//IAAAAI+AAAX0AAn5AAT0DrAB//EAvgCPIH+fgB+AAfgO0N8H8gAL5vYG99wAAF//AA7/YAAA74AAf/AAAAjyAAH6AAL9AAP8AE+wHtEABvneIAAAj/MAAACf9AAAB/fPIABPoB",
"7hAvwAA/wG8QAArQbxAACtBvEAAK0G8QAArQbxAACtBvEAAK0F/////QC////9AAAAAK0AD////AAP///kBP////8E/////gAAABqhAAAE1gAAAIwgAAAscAAAAv////8E/////wBvUPwh9wH3CtIJ4wH3AfcA/C",
"BvVPRPRPRPRPRPRPRPRPRPRPRPRPRPRPcCvwBvIG8gHbAuoG8gbyK/FPcJ+jERBd8wAAAAAAAAAAAAAAngAAAADaAAAAAAAAAAAAAAAAT////lBP////4AAAAAjwT/////BP////8E8wAAjwL/////AJ////8AAC",
"9QAAAG8QAAAAAAAAAAAAAAAAAAAAn///5T/////k8wAAj0/////0/////08wAAAD/////wn////wDpL1AAAATzTzTzTzTzTzTzTzAADLAAAAAfcAAAAAAAAAAAAAAAAAAAAAAAn///5QP////+BPMAAI8E8wAAjw",
"TzAACPBPMAAI8D/////gCf///lAAAMsAAAAA9wAAAAAAAAAAAAAAAAAAAAAAT0AACPBPQAAI8E9AAAjwT0AACPBPQAAI8E9AAAjwP////+AJ///+YAAADLAAAAAAD3AAAAAAAAAAAAAAAAAAAAj////+QB//////",
"0D9QAAAK4D9QAAAK4D9QAAAK4D//////4D//////4D9QAAAK4D9QAAAK4D9QAAAK4AAATzAAAAAI8AAAAAAAAAAAAAAAAAA//////wP/////8D9QAAAAA/UAAAAAP////4AD////+AA/UAAAAAP1AAAAAD//////",
"A//////wH2XyAAAAP1P1P1P1P1P1P1P1P1P1AAANoAAAAAAfYAAAAAAAAAAAAAAAAAAACf////5AL//////AT0AAAAvQT0AAAArQT0AAAArQT0AAAArQT0AAAArQT0AAAAvQL//////ACf////5AAAANoAAAAAAf",
"YAAAAAAAAAAAAAAAAAAAT0AAAArQT0AAAArQT0AAAArQT0AAAArQT0AAAArQT0AAAArQT0AAAArQT0AAAAvQL//////ACf////5AAH+0AQAAEEz1AAAAAAAAAAAAAABP///+YE/////wT0AACPBPQAAI8E9AAAjw",
"T0AACPBPQAAI8E9AAAjwAAn6MRAAAAEF3zAAAAAAAAAAAAAAAAAAP+EAAArQP/wAAArQP5+gAArQP0f4AArQP0CfYArQP0AL9ArQP0AA3irQP0AALtvQP0AAA//QP0AAAF/QAB9rwAAAH2vAAAAAAAAAT0AACPBP",
"QAAI8E9AAAjwT0AACPBPQAAI8E9AAAjwP////+AJ///+YAAC9csAAAAC9csAAAAAAAAAAE9AAAAK0E9AAAAK0E9AAAAK0E9AAAAK0E9AAAAK0E9AAAAK0E9AAAAK0E9AAAAL0C//////wAn////+QAAAAPgAAAAA",
"+AAAAAD4AC3///YAn///sAC8AAAAALwAAAAAvAAAAACv////8C3////wT0T0FBT0T0T0T0T0T0T0Cv+wTgC3bQC4TgC3Cv/AAAAAAAAAAAAAAAAAAAAAT0vD9E9Lw/RP////8k/////yAAAAAAAAAAAAAAAAAAAA",
"T//////AT//////AAAAAAAAAAAAAAAAAAAAAAAAAAH////+AD/////gB9gAAAAj/////AI/////wCP////8Aj/////AAH2AAAAAA/////4AH////+AQMcwBvGgAAIAAFAAAFAAAAAAAhAAQA9AQMAAAAACIABgD0",
"BgwYAAAAIwANAPUNCzwAAAAkAA0A8w0PhAAAACUADwD0DwzmAAAAJgAPAPQPDEABAAAnAAQA9AQMmgEAACgABAD0BAyyAQAAKQAEAPQEDMoBAAAqAAgA9AgM4gEAACsABwD4BwgSAgAALAADAP4DBC4CAAAtAAgA",
"+ggGNAIAAC4AAwD+AwJMAgAALwAIAPQJDE8CAAAwAA0A9A0MhQIAADEABgD0BgzTAgAAMgANAPQNDPcCAAAzAA0A9A0MRQMAADQADAD0DAyTAwAANQANAPQNDNsDAAA2AA0A9A0MKQQAADcACwD0Cwx3BAAAOAAN",
"APQNDLkEAAA5AA0A9A0MBwUAADoAAwD2AwpVBQAAOwADAPYDDGQFAAA8AAgA9wgJdgUAAD0ACgD5CgeaBQAAPgAIAPcICb0FAAA/AAsA9AsM4QUAAEAADQD0DQwjBgAAQQANAPQNDHEGAABCAA0A9A0MvwYAAEMA",
"DQD0DQwNBwAARAANAPQNDFsHAABFAAwA9AwMqQcAAEYADAD0DAzxBwAARwANAPQNDDkIAABIAA4A9A4MhwgAAEkABAD0BAzbCAAASgAMAPQMDPMIAABLAA0A9A0MOwkAAEwADAD0DQyJCQAATQAPAPQPDNcJAABO",
"AA0A9A0MMQoAAE8ADQD0DQx/CgAAUAANAPQNDM0KAABRAA4A9A4MGwsAAFIADQD0DQxvCwAAUwANAPQNDL0LAABUAAwA9AwMCwwAAFUADQD0DQxTDAAAVgAQAPQQDKEMAABXABMA9BMMAQ0AAFgADQD0DQxzDQAA",
"WQANAPQNDMENAABaAA0A9A0MDw4AAFsABAD0BAxdDgAAXAAIAPQJDHUOAABdAAQA9AQMqw4AAF8ADQAADQLDDgAAYAADAPADENAOAABhAAsA9wsJ6A4AAGIACwD0CwwaDwAAYwALAPcLCVwPAABkAAsA9AsMjg8A",
"AGUACwD3CwnQDwAAZgAHAPQHDAIQAABnAAsA9wsNLBAAAGgACwD0Cwx0EAAAaQADAPQDDLYQAABqAAT99AcQyBAAAGsACgD0CwwAEQAAbAAFAPQFDEIRAABtABAA9xAJYBEAAG4ACwD3CwmoEQAAbwALAPcLCdoR",
"AABwAAsA9wsNDBIAAHEACwD3Cw1UEgAAcgAIAPcJCZwSAABzAAsA9wsJxRIAAHQABwD0Bwz3EgAAdQALAPcLCSETAAB2AA0A9w0JUxMAAHcAEQD3EQmOEwAAeAALAPcLCdsTAAB5AAsA9wsNDRQAAHoACwD3CwlV",
"FAAAewAFAPQFDIcUAAB8AAMA8wMPpRQAAH0ABQD0BQy8FAAAfgAGAPoHBtoUAADhAAwA8gwO7xQAAOkACgDyCw5DFQAA7QADAPIEDpAVAADzAAsA8gsOrBUAAPoACwDyCw75FQAAwQANAPANEEYWAADJAAwA8AwQ",
"rhYAAM0ABADwBBAOFwAA0wANAPANEC4XAADaAA0A8A0QlhcAAPEACwDzCw3+FwAA0QANAPEND0YYAAD8AAsA8wsNqBgAANwADQDxDQ/wGAAAvwALAPQLDFIZAAChAAMA9AMMlBkAALAABwD0BwymGQAAJiAJAP4J",
"AtAZAAATIAsA+gsG2RkAABQgDQD6DQb6GQAArCANAPQNDCEaAAAfoB+gH6AfoB+gH6AfoB+gBTAAAB+gH6Afq/Afq/Afq/AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAG9QA/gAAAzgAK8QD///////MP//",
"////8wAL8ACPIAAA+gAN0AAAX3EC+AAH///////Af//////8AD9wAfoAAArxAH9AAAAAAAnyAAAAn/////5AT//////+B/QAnyAL8H9ACfIAAAf0AJ8gAABP/////+QAn//////gAAAJ8gC/AAAAnyAK8X9ACfIA",
"vwT//////+AJ/////+QAAACfIAAAAAAJ8gAAAAbv9wAAADgB8wHzAABfoD8gD1AAf/QD8gD1AJ/iAB8wHzC/0QAAbv9xz7AAAAAAAu+QAAAAAATvgE3/sQAF/2ANgAyAB/9AAPcAygDuIAANgAyACxAAAE3/wQCv",
"////0gAAX//////AAAj0AAAA3gAAjzAAAAAAAAb3AAAAAAAAr/1QAAAAAC+jv9UAO0AC+QA7/EX2AC+QAATP72AC+QAAAE3+UA///////+9QXv////+QdR+gH6AfoAAAAAAAAAAAAAAAAAAAAAAAAAXpD/cvkC+Q",
"L5AvkC+QL5AvkC+QD/cG6R+wHfcB+gH6AfoB+gH6AfoB+gH6HfcfsAAPwAACD8AwX9/u8jv//6IAz/oAB/rPUAPBKyAAAAAAAAAAAAAAAAAAAAAAAAAAAABvQAAG9AC///+r///6AG9AAAb0AAAAAAAAAAAvkvkv",
"crAf///1H///9QAAAAAAAAAAAAAAAAAAAAAvkvkAAAAGMAAAA/QAAAHuEAAAzzAAAJ9QAABvgAAAP7AAAB7RAAAM8wAACfUAAADoAAAACgAAAAAE7/////kA7//////0H6AAAAf/YfoAAAn+9x+gABz6X3H6AC34",
"BPcfoE71AE9x+m/jAAT3H+/SAABPcf+xAAAF9g7//////0Be/////5AAL/UB3/UL/fWPtvUABvUABvUABvUABvUABvUABvUABvUABvUE7/////kA7//////0H6AAAABfYAAAAAAE9wAAAAAAX2BO//////QO////",
"//kB+gAAAAAAH6AAAAAAAfoAAAAAAB///////3H///////cF7////9IA//////+wL5AAAADeAAAAAAAN4AAAAAAA3QAB/////8AAH/////8wAAAAAAb1AAAAAABfYvkAAAAG9Q7//////zBe/////4AAAAAM9wAA",
"AAHP9wAAAB3/9wAAAt/G9wAALvoE9wAD73AE9wA/9AAE9wDv//////Lv//////IAAAAE9wAAAAAE9wAAAAAE9wAf//////9x///////3H6AAAAAAAfoAAAAAAB+gAAAAAAH//////5Af//////9AAAAAAAX2AAAA",
"AABPcfoAAAAF9g7//////0BO/////5AE7////4AA7/////gAH6AAAAAAAfoAAAAAAB+gAAAAAAH//////5Af//////9B+gAAAAX2H6AAAABPcfoAAAAF9g7//////0Be/////5D/////sA//////cAAAAAH6AAAA",
"AB+gAAAAAfoAAAAAH6AAAAAB+gAAAAAfoAAAAAH6AAAAAB+gAAAAAfoAAAAAH6AE7/////kA7//////1H6AAAABfcfoAAAAE9x+gAAAAX2Df//////MP//////9R+gAAAAX2H6AAAABPcfoAAAAF9g7//////0Be",
"/////5AG7/////cB///////yL5AAAABvU/gAAAAG9S+QAAAAb1H///////UG7/////9QAAAAAAb1AAAAAABvUAAAAAAG9Q///////yBe/////4AvkvkAAAAAAAAAAAAvkvk/g/gAAAAAAAAAAAAsY/g/YrAAAAWA",
"AAPPoAK/+RCP+yAA73AAAI/6IAACr/kQAAPPoAAABYAf////9B/////0AAAAAAAf////9B/////0AAAAAAAAAAAAAAogAAAP+RAABM/3AAAF7+QAAB34AAXv0wPP5wAP+RAACyAAAI/////5CP/////1AAAAAD+A",
"AAAAA/gAAAAAP4AAAAAD+AAs////UAr///+QAM8AAAAAAAAAAAAAzwAAAAAM8AAAAATv////+ADv//////QfoAAAAF9h+gAAAAT3H6Bu/5BPcfoPUA9U9x+i9AD3T3H6D1APdPcfoG7///9x+gAAAAAADv//////",
"cF7/////9wTv////+QDv//////QfsAAAAF9x+gAAAAT3H6AAAABPcfoAAAAE9x///////3H///////cfoAAAAE9x+gAAAAT3H6AAAABPcfoAAAAE9x//////0wH//////9AfsAAAAM8B+gAAAAzwH7AAAADPAf//",
"////4B///////1H7AAAABPcfoAAAAE9x+wAAAAT3H///////Qf//////kATv/////2D///////YfoAAAAAAB+gAAAAAAH6AAAAAAAfoAAAAAAB+gAAAAAAH6AAAAAAAfoAAAAAAB+gAAAAAAD///////YF7/////",
"9h//////+QH///////QfsAAAAF9x+gAAAAT3H6AAAABPcfoAAAAE9x+gAAAAT3H6AAAABPcfoAAAAE9x+wAAAAX3H///////Qf//////kB//////9x//////9x+gAAAAAB+gAAAAAB+gAAAAAB/////8AB/////8",
"AB+gAAAAAB+gAAAAAB+gAAAAAB//////9x//////9x//////9x//////9x+gAAAAAB+gAAAAAB+gAAAAAB/////8AB/////8AB+gAAAAAB+gAAAAAB+gAAAAAB+gAAAAAB+gAAAAAAXv////+AD///////MfoAAA",
"AF9h+gAAAAAAH6AAAAAAAfoAAAAAAB+gAAD//2H6AAAP//YfoAAAAF9h+gAAAAX2D///////QF7/////kB+gAAAAD7AfoAAAAA+wH6AAAAAPsB+gAAAAD7AfoAAAAA+wH///////sB///////7AfoAAAAA+wH6AA",
"AAAPsB+gAAAAD7AfoAAAAA+wH6AAAAAPsB+gH6AfoB+gH6AfoB+gH6AfoB+gH6AfoAAAAAAC+QAAAAAC+QAAAAAC+QAAAAAC+QAAAAAC+QAAAAAC+QAAAAAC+QAAAAAC+QAAAAAC+f0AAAAC+d//////9k3/////",
"oB+gAAAH/AH6AAAE/hAfoAAC/zAB+gAB32AAH6AAv5AAAf///8AAAB////wAAAH6AAv5AAAfoAAd9gAB+gAAL/MAH6AAAE/hAfoAAAB/wB+gAAAAAAH6AAAAAAAfoAAAAAAB+gAAAAAAH6AAAAAAAfoAAAAAAB+g",
"AAAAAAH6AAAAAAAfoAAAAAAB+gAAAAAAH///////cf//////9x/1AAAACP8B//MAAAX/8B/f4gAD/+8B+n/QAu9M8B+gn7HfcM8B+gDP75AM8B+gAd/AAM8B+gACwQAM8B+gAAAAAM8B+gAAAAAM8B+gAAAAAM8B",
"+gAAAAAM8B/1AAAAX2H/8wAABfYf3+EAAF9h+n+wAAX2H6CvkABfYfoA32AF9h+gAu8wX2H6AAT+FfYfoAAH/F9h+gAACv32H6AAAAz/YfoAAAAe9gXv////+AD///////MvoAAAAG9i+QAAAAX2L5AAAABfYvkA",
"AAAF9i+QAAAAX2L5AAAABfYvkAAAAF9i+gAAAAb2D///////MF7/////gB//////+AH///////MfoAAAAF9h+gAAAAX2H6AAAABfYfoAAAAF9h///////0H//////4AfoAAAAAAB+gAAAAAAH6AAAAAAAfoAAAAA",
"AAXv////+AAP//////8wL6AAAABvYC+QAAAAX2AvkAAAAF9gL5AAAABfYC+QAAAAX2AvkAAAAF9gL5AAAABfYC+gAAAAb2AP///////9Be///////S//////+AL///////MvoAAAAF9i+QAAAAX2L5AAAABfYvoA",
"AAAF9i///////zL//////4AvkAAK+QAC+QAADPcAL5AAAB31AvkAAAAu8wXv////9wD///////IvkAAAAG9T+AAAAAAAL5AAAAAAAP//////cAbv/////zAAAAAABvUAAAAAAG9S+QAAAAb1D///////IF7/////",
"cL///////b///////QAADPAAAAAADPAAAAAADPAAAAAADPAAAAAADPAAAAAADPAAAAAADPAAAAAADPAAAAAADPAAAAAADPAAAC+QAAAAX2L5AAAABfYvkAAAAF9i+QAAAAX2L5AAAABfYvkAAAAF9i+QAAAAX2L5",
"AAAABfYvkAAAAF9i+gAAAAb2D///////MF7/////gC/QAAAAAAr0CfYAAAAAP7AB/gAAAADPMACPcAAABfoAAA7xAAAN8QAABvkAAH+AAAAA3yAB7gAAAABPsAj2AAAAAAv0L9AAAAAAAvyvUAAAAAAAn/wAAAAA",
"AAAf8wAAAE+QAACvgAAAvxDuAAAP/gAAH8AJ9AAF//MABvYAP5AAv2+QAM8QAN8AH8DuAB+wAAj1BvYJ9Af2AAAvoM8QP5DPAAAA3y+wAN8voAAAB/z2AAj89QAAAC//AAAv/wAAAADPoAAA36AAAAAG9QAAB/QA",
"AB7zAAAD/hBP4gAC70AAf9AA32AAAK+wv6AAAADP38AAAAAB7+EAAAAAHv4QAAAADP38AAAACvsL+QAAB/0ADfYABP4gAC70Ae8wAAA/4W+gAAAAz0CvcAAAn4AB70AAb9AABP4gP/IAAAj8HvYAAAAN//sAAAAA",
"L/4QAAAAAI9gAAAAAAb1AAAAAABvUAAAAAAG9QAAAAAAb1AAAD///////1P///////UAAAAACPwQAAAACvoAAAAAHPgAAAAALvYAAAAAT/QAAAAAb9IAAAAAj8EAAAAAr6AAAAAAP///////U///////9S/5L/kv",
"kC+QL5AvkC+QL5AvkC+QL/kv+ZAAAAAOgAAAAK9QAAAAzyAAAAHtEAAAA/sAAAAG+AAAAAn1AAAADPIAAAAe0QAAAD8wAAAAYz/5P/kC+QL5AvkC+QL5AvkC+QL5P/k/+S///////2L///////ZvUvgPwAAAAAAA",
"AAAAAAAAAAAAAAAAAAAv////5wL/////8gAAAAB/Qv/////0L/////9C+QAAB/QvkAAAf0D/////9AXv////QC+QAAAAAvkAAAAAL5AAAAAC/////3Av/////yL5AAAH9C+QAABvQvkAAAb0L5AAAG9C+QAAB/Qv",
"/////yL/////cAbv////Mf/////zP5AAAAAD+AAAAAA/gAAAAAP4AAAAAD+QAAAAAf/////0Bu////9AAAAAAO0AAAAADtAAAAAA7QG/////0I/////9CvEAAA/QrxAAAO0K8QAADtCvEAAA7QrxAAAP0I/////9",
"Ab/////QBu///+cB//////I/kAAAf0P/////9D//////Q/gAAAAAP5AAAAAB//////QG7////0AG7/9g///2L5AAAv//9i///2L5AAAvkAAC+QAAL5AAAvkAAC+QAAL5AAAI////5AP/////8F9gAACvFfYAAArx",
"X2AAAK8V9gAACvFfYAAArxP/////8Qj/////EAAAAArxAAAAAK8QC/////AAv///5QAvkAAAAAL5AAAAAC+QAAAAAv////9wL/////8i+gAAB/QvkAAAb0L5AAAG9C+QAABvQvkAAAb0L5AAAG9C+QAABvQvkvkE",
"IvkvkvkvkvkvkvkvkvkAAK8QAArxAAAjAAAK8QAArxAACvEAAK8QAArxAACvEAAK8QAArxAACvEAAK8QAAvw///9D//9MC+QAAAAAvkAAAAAL5AAAssS+QAC70AvkAHfUAL5AM9wAC///5AAAv//+gAAL5Ad9wAC",
"+QAe9QAvkAA/8wL5AABP4S+QAvkAL5AC+QAvkAL5AC+QAvkAL5AC+QAf/6Bu+i////////wgL////////6AvoAAfsAAOwC+QAA+wAA7AL5AAD7AADsAvkAAPsAAOwC+QAA+wAA7AL5AAD7AADsAvkAAPsAAOwC//",
"///3Av/////yL6AAAH9C+QAABvQvkAAAb0L5AAAG9C+QAABvQvkAAAb0L5AAAG9ABu///+cB//////I/kAAAjzP4AAAH9D+AAAB/Q/gAAAf0P5AAAH8x//////IG7///5wAv////9wL/////8i+QAAB/QvkAAAb0",
"L5AAAG9C+QAABvQvkAAAf0L/////8i/////3AvkAAAAAL5AAAAAC+QAAAAAvkAAAAAAb/////An/////wL8QAAD8C/AAAA/AvwAAAPwL8AAAD8C/EAAA/An/////wBz////8AAAAAA/AAAAAAPwAAAAAD8AAAAAA",
"/AAG7///Ef////EvkAAAAvkAAAAvkAAAAvkAAAAvkAAAAvkAAAAvkAAAAAfv///nAv/////yP4AAAAAC/////lAH/////wAAAAAI8wAAAACPMv/////xCP///+UAL5AAAvkAAC+QAAL///Yv//9i+QAAL5AAAvkA",
"AC+QAAL5AAAP//9gbv/2L5AAAH9C+QAAB/QvkAAAf0L5AAAH9C+QAAB/QvkAAAf0L5AAAH9A//////IG7///9wBvkAAAAO4QzzAAAI9wA/sAAC/QAAr0AAr0AAAv0AP7AAAAj2DPIAAAAO5vkAAAAAb/8QAAAAAN",
"9wAAAD+QAAr8AAB/YN8QAf/0AA3wBvcAj8+wBPkAH9AP8d8wrzAAn0f5Bvsf0AAD+98gDvn3AAAM/7AAf/8QAABv9AAB/6AAAAD9AAAI9AAAHvMAA/8gP+IB70AAT9HPUAAAb/9wAAAAz9AAAACP75AAAF/Av2AA",
"P+EB30Ae8wAC/yBfYAAAnxX2AAAJ8V9gAACfFfYAAAnxX2AAAJ8V9gAACfFfcAAArxP/////8Qj/////EAAAAAnxAAAAAK8QC/////AAv///5QAv/////0L/////9AAAAAr3AAAAPdMAAAB/kAAAAs5QAAAF/BAA",
"AAL/////9C//////QAPdAM+gDsAA7AAfwArkAJ9gAPwADsAA7AAM+gA90C+S+S+S+S+S+S+S+S+S+S+S+S+S+S+QP6AC32AC+AAvkAL7AAj0AL8wL5AC+QAvgC32A/oAj8YSAQOv4AAAAAAAAAAAAAAAAAAAAAAN",
"0AAAAAAfoAAAAABPYAAAAAAAAAAAAAAAAAAAL////+cAL/////8gAAAAAH9AL/////9AL/////9AL5AAAH9AL5AAAH9AD/////9ABe////9AAACPIAAAAAzwAAAAAPsAAAAAAAAAAAAAAAAAAG7///5wH/////8j",
"+QAAB/Q//////0P/////9D+AAAAAA/kAAAAAH/////9Abv////QL8A7QH5AAAAAAL5AvkC+QL5AvkC+QL5AvkC+QAAAfkAAAAAX2AAAAAI8gAAAAAAAAAAAAAAAAAG7///5wH/////8j+QAACPM/gAAAf0P4AAAH",
"9D+AAAB/Q/kAAAfzH/////8gbv///nAAAB+gAAAABPYAAAAAjzAAAAAAAAAAAAAAAAAC+QAAB/QvkAAAf0L5AAAH9C+QAAB/QvkAAAf0L5AAAH9C+QAAB/QP/////yBu////cAAAAPwAAAAAAC+AAAAAAAb1AAAA",
"AAAAAAAABO/////5AO//////9B+wAAAAX3H6AAAABPcfoAAAAE9x+gAAAAT3H///////cf//////9x+gAAAAT3H6AAAABPcfoAAAAE9x+gAAAAT3AAAI8wAAAAAL8AAAAAAOwAAAAAAAAAAAH//////3H//////3",
"H6AAAAAAH6AAAAAAH6AAAAAAH/////wAH/////wAH6AAAAAAH6AAAAAAH6AAAAAAH//////3H//////3DtAfkF9gAAAfoB+gH6AfoB+gH6AfoB+gH6AfoB+gH6AAAAD7AAAAAAA/cAAAAAAH9AAAAAAAAAAAAAXv",
"////+AD///////MvoAAAAG9i+QAAAAX2L5AAAABfYvkAAAAF9i+QAAAAX2L5AAAABfYvkAAAAF9i+gAAAAb2D///////MF7/////gAAAAPsAAAAAAD9wAAAAAAf0AAAAAAAAAAAAL5AAAABfYvkAAAAF9i+QAAAA",
"X2L5AAAABfYvkAAAAF9i+QAAAAX2L5AAAABfYvkAAAAF9i+QAAAAX2L6AAAABvYP//////8wXv////+AAB7pMCAAAAFt9gAAAAAAAAAAAAAAAC/////3Av/////yL6AAAH9C+QAABvQvkAAAb0L5AAAG9C+QAABv",
"QvkAAAb0L5AAAG9AAAL+kgEAAAAAF99gAAAAAAAAAAH/UAAABfYf/zAAAF9h/f4QAAX2H6f7AABfYfoK+QAF9h+gDfYAX2H6AC7zBfYfoABP4V9h+gAAf8X2H6AAAK/fYfoAAADP9h+gAAAB72AACvH8AAAArx/A",
"AAAAAAAAAAAAAAAAL5AAAH9C+QAAB/QvkAAAf0L5AAAH9C+QAAB/QvkAAAf0L5AAAH9A//////IG7///9wAAAJ8u0AAAAAny7QAAAAAAAAAAAvkAAAAF9i+QAAAAX2L5AAAABfYvkAAAAF9i+QAAAAX2L5AAAABf",
"YvkAAAAF9i+QAAAAX2L5AAAABfYvoAAAAG9g///////zBe/////4AAAAAC+QAAAAAvkAAAAAAAAAAAAAAAAAAAAvkAHP///3AJ////sAC/AAAAAAvwAAAAAL8AAAAACf/////1HP////9S+S+QAAUi+S+S+S+S+S",
"+S+S+Qbv5wHyAvJPIB9E8gH0HyAvIG7/cAAAAAAAAAAAAAAAAAAAAAAAAAAAAC+U929S+U929S//////cv/////3AAAAAAAAAAAAAAAAAAAAAAAAAAAAAC///////0L///////QAAAAAAAAAAAAAAAAAAAAAAAAA",
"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",
"AA/TAP/gAN8QDfEA3xAN8QDfEA3xAN8QDfEA3xD/4A/TAAAJ9gAAAJ9gAC+r+r4G////8wKf/4EAC//5AAb+P/MACkB4AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAB/QAAAf0AAAH9AAv///+L////gAH9AAAB/Q",
"AAAAAAAAAAAAD+D+D8DCD////0D////0AAAAAAAAAAAAAAAAAAAAAAAAD+AP4AAAAABkAAAABPQAAAAu8gAAAN9AAAAL9wAAAJ+QAAAG/AAAAE/RAAAC7yAAAA30AAAAv3AAAADpAAAAAKAAAAAAAs//////wgDP",
"///////AD/AAAABO/wD/AAAAb//wD/AAAJ/2/wD/AAG/5A/wD/AC39IA/wD/BO+xAA/wD/b/kAAA/wD//2AAAA/wD/9AAAAA/wDP///////AAs//////wgAAC/8ACf/wBv//BP9P8FZA/wAAD/AAAP8AAA/wAAD/",
"AAAP8AAA/wAAD/AAAP8AAs//////wgDP//////+wD/AAAAAA/wAAAAAAAA/wAAAAAAAA/wAAAAAAAA/wAs//////+wDP//////wgD/AAAAAAAAD/AAAAAAAAD/AAAAAAAAD////////wD////////wADz/////5g",
"AN///////yAP4AAAAAn1AAAAAAAAn2AAAAAAAAn2AAC//////0AAC//////3AAAAAAAAH9AAAAAAAAD+AAAAAAAAD+AP4AAAAAH+AN///////6ADz//////BAAAAAAHPoAAAAAHf+gAAAALf/6AAAALv6foAAAPv",
"0l+gAAT/wQX6AAX/oABfoAb/gAAF+gDv//////+O///////4AAAAAF+gAAAAAAX6AAAAAABfoAAP////////AP////////AP8AAAAAAAAP8AAAAAAAAP8AAAAAAAAP///////CAP///////7AAAAAAAAD/AAAAAA",
"AAD/AAAAAAAAD/AP8AAAAAD/AM///////7ACz//////CAALP/////QAAz//////QAA/wAAAAAAAA/wAAAAAAAA/wAAAAAAAA///////8IA////////sA/wAAAAAP8A/wAAAAAP8A/wAAAAAP8A/wAAAAAP8Az///",
"////sALP/////8IA//////sQ//////+gAAAAAC/QAAAAAB/QAAAAAB/QAAAAAB/QAAAAAB/QAAAAAB/QAAAAAB/QAAAAAB/QAAAAAB/QAAAAAB/QAAAAAB/QAs//////wgDP///////AD/AAAAAA/wD/AAAAAA/w",
"D/AAAAAA/wDf///////gCv//////+gDvAAAAAA/wD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wDP///////AAs//////wgAD3/////+xAN///////6AP4AAAAAH9Af0AAAAAH+Af0AAAAAH+AP4AAAAAH+AN///////+",
"ADz//////+AAAAAAAAH+AAAAAAAAH+AAAAAAAAH9AN///////6AD3/////+xAA/gD+AAAAAAAAAAAAAAAAAAAA/gD+Af0f0AAAAAAAAAAAADMf0f0focEAAAAGYAAAPPcAAZ/+MAbv+AAL/8IAAO+wAAAL/8IAAA",
"Xv+AAAAZ/+MAAAPPcAAAAGYAD/////9g//////YAAAAAAAD/////9g//////YAAAAAAAAAAAAAAAAAAAAAAKIAAAAP+AAAAJ/+UAAAPP+yAAAG//QAAAP/cAAH//QAPf+yAJ/+QAAP+AAAAKIAAAAH//////sX//",
"////+QAAAAAC/QAAAAAB/QAAAAAB/QAAAAAC/QAI7///+QBf////sQB/cAAAAAAAAAAAAAAAAAAAAACPcAAAAACPcAAAAALP/////8IAz///////sA/wAAAAAP8A/wCf/5AP8A/wX///YP8A/wnwAPkP8A/wrwAO",
"oP8A/wnwAOoP8A/wX/////8A/wCf////8A/wAAAAAAAAz///////8ALP//////8AAs//////wgC////////AD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wD////////wD////////wD/AAAAAA/wD/AAAA",
"AA/wD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wAP//////5wAP///////0AP8AAAAAj3AP8AAAAAf3AP8AAAAAj3AP///////1AP///////5AP8AAAAAD/AP8AAAAADvAP8AAAAADvAP8AAAAAD/AP///////8AP////",
"///CAALP//////8Az///////8A/wAAAAAAAA/wAAAAAAAA/wAAAAAAAA/wAAAAAAAA/wAAAAAAAA/wAAAAAAAA/wAAAAAAAA/wAAAAAAAA/wAAAAAAAAz///////8ALP//////8AD///////wgD////////AD/AA",
"AAAA/wD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wD/AAAAAA/wD////////AD///////wgAP///////gD///////4A/wAAAAAAAP8AAAAAAAD/AAAAAAAA/wAAAA",
"AAAP//////AAD//////wAA/wAAAAAAAP8AAAAAAAD/AAAAAAAA///////+AP///////gD///////4P///////g/wAAAAAAD/AAAAAAAP8AAAAAAA/wAAAAAAD//////wAP//////AA/wAAAAAAD/AAAAAAAP8AAA",
"AAAA/wAAAAAAD/AAAAAAAALP/////8IAz///////wA/wAAAAAP8A/wAAAAAAAA/wAAAAAAAA/wAAAAAAAA/wAAAP//8A/wAAAP//8A/wAAAAAP8A/wAAAAAP8A/wAAAAAP8Az///////wALP/////8IAD/AAAAAA",
"r0D/AAAAAAr0D/AAAAAAr0D/AAAAAAr0D/AAAAAAr0D/AAAAAAr0D////////0D////////0D/AAAAAAr0D/AAAAAAr0D/AAAAAAr0D/AAAAAAr0D/AAAAAAr0AP8A/wD/AP8A/wD/AP8A/wD/AP8A/wD/AP8AAA",
"AAAADvAAAAAAAA7wAAAAAAAO8AAAAAAADvAAAAAAAA7wAAAAAAAO8AAAAAAADvAAAAAAAA7wAAAAAAAO8O8AAAAADvDvEAAAAA7wr///////wBv//////CAP8AAAAD/0D/AAAAHvcA/wAAAL+gAP8AAAj8AAD/AA",
"BP4QAA/wAB7yAAAP////gAAAD/////IAAA/wAB3+EAAP8AAC78AAD/AAAC76AA/wAAAD/3AP8AAAAE/0D/AAAAAAAA/wAAAAAAAP8AAAAAAAD/AAAAAAAA/wAAAAAAAP8AAAAAAAD/AAAAAAAA/wAAAAAAAP8AAA",
"AAAAD/AAAAAAAA/wAAAAAAAP////////D////////w/7AAAAAC77AP/5AAAADf+wD//2AAAL/vsA/0/0AAj+X7AP8H/yBv80+wD/AJ/V/1BPsA/wAL//cAT7AP8AAd+gAE+wD/AAArAABPsA/wAAAAAAT7AP8AAA",
"AAAE+wD/AAAAAABPsA/wAAAAAAT7AA/7AAAAAP8A//kAAAAP8A//9gAAAP8A/0/0AAAP8A/wf+IAAP8A/wCf0QAP8A/wAM+wAP8A/wAB35AP8A/wAAL/YP8A/wAABP9P8A/wAAAG//8A/wAAAAn/8A/wAAAAC/8A",
"As//////wgDf//////+wD/AAAAAB/gD+AAAAAA/wD+AAAAAA/wD+AAAAAA/wD+AAAAAA/wD+AAAAAA/wD+AAAAAA/wD+AAAAAA/wD/AAAAAA/gDf//////+wAs//////wgAP///////CD////////A/wAAAAAP8P",
"8AAAAAD/D/AAAAAA/w/wAAAAAP8P///////8D///////wg/wAAAAAAAP8AAAAAAAD/AAAAAAAA/wAAAAAAAP8AAAAAAAAs//////wgAN///////7AA/wAAAAAf4AD+AAAAAA/wAP4AAAAAD/AA/gAAAAAP8AD+AA",
"AAAA/wAP4AAAAAD/AA/gAAAAAP8AD+AAAAAA/wAP8AAAAAD+AA3////////4As////////gP///////CAP///////8AP8AAAAAD/AP8AAAAAD/AP8AAAAAD/AP8AAAAAD/AP///////8AP///////CAP8AAAz6AA",
"AP8AAALvcAAP8AAABP9AAP8AAAAI/hAP8AAAAAv8AAPP/////7EA3///////oA/gAAAAAf0B/QAAAAAAAB/QAAAAAAAA/gAAAAAAAA3//////7EALP//////sAAAAAAAAf0AAAAAAAAf4B/gAAAAAf0A7///////",
"sAPf/////7EAr///////9a////////UAAAL9AAAAAAAC/QAAAAAAAv0AAAAAAAL9AAAAAAAC/QAAAAAAAv0AAAAAAAL9AAAAAAAC/QAAAAAAAv0AAAAAAAL9AAAAAAAC/QAAAA/gAAAAAP8A/gAAAAAP8A/gAAAA",
"AP8A/gAAAAAP8A/gAAAAAP8A/gAAAAAP8A/gAAAAAP8A/gAAAAAP8A/gAAAAAP8A/gAAAAAP8A/wAAAAAP4A3///////sALP/////8IAH/IAAAAAAB7zCPsAAAAAAJ+gAO9QAAAAAv8gAF/QAAAAC/gAAAz3AAAA",
"T+AAAAP/EAAA31AAAACvkAAH/AAAAAAf8wAe8wAAAAAH/ACfoAAAAAAA31L/EAAAAAAAX+z3AAAAAAAAC//gAAAAAAAAAv9QAAAAP+AAAAn9AAAAr2DfMAAA7/IAAA/xB/kAAF//gAAG+gAf8AAL+P4AAM9QAL9Q",
"Af8M9AAf4AAG+wBvoG+gB/kAAA/xDPQB/wDfMAAAr2L+AAv1P9AAAAT8j5AAX7n4AAAADv7zAAD/7yAAAACf/QAACf/AAAAAA/9wAABP9gAAAAAN8QAAAO8QAAAe+AAAAB34AD/2AAAM+wAAX/QACf0QAAB/4gf+",
"IAAAAK/V/0AAAAAAz/9gAAAAAAL/wAAAAAAAz/9gAAAAAK/V/0AAAAB/4gf+IAAAX/QACf0QAD/2AAAM+wAe+AAAAB34AF/hAAAACPwAn8AAAAT/IADfkAAC71AAAv9QAN+QAAAG/yCv0AAAAAr9j/IAAAAADf/2",
"AAAAAAA/+gAAAAAAAL8wAAAAAAAL8wAAAAAAAL8wAAAAAAAL8wAAAAAAAL8wAAAAH////////gH////////gAAAAAABf+QAAAAAAj/cAAAAAAK/0AAAAAAHP4gAAAAAD78EAAAAABP+gAAAAAAf/cAAAAAAJ/1AA",
"AAAADP4wAAAAAAH////////gH////////gAP/xD/8Q/gAP4AD+AA/gAP4AD+AA/gAP4AD+AA//EP/xCgAAAAAOkAAAAAv3AAAAAd9AAAAALvIAAAAE/RAAAABvwAAAAAn5AAAAAL9wAAAAHfQAAAAC7yAAAABPQA",
"AAAAZB//Af/wAP8AD/AA/wAP8AD/AA/wAP8AD/AA/wH/8B//AA////////8A////////8E+gH9AN8QAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAB//////kB//////9QAAAAAG+AAAAAAG+R//////+R//",
"////+R/gAAAG+Q/gAAAG+Q3/////+QPf////+Q/gAAAAAA/gAAAAAA/gAAAAAA/gAAAAAA//////kA//////9g/wAAAG+Q/gAAAF+Q/gAAAF+Q/gAAAF+Q/gAAAF+Q/wAAAG+Q//////9g//////kAPf////+ADv",
"/////4Af4AAAAAAB/QAAAAAAH9AAAAAAAf0AAAAAAB/QAAAAAAH+AAAAAAAO//////gAPf////+AAAAAAA7wAAAAAA7wAAAAAA7wAAAAAA7wCf/////wb//////wn2AAAA7wn1AAAA7wn1AAAA7wn1AAAA7wn1AA",
"AA7wn2AAAA7wb//////wCf/////wA9////6ADv/////1H+AAAAf4H9AAAAb4H//////4H//////4H9AAAAAAH+AAAAAADv/////4A9/////4A8//8w3///MP4AAAD+AAAA////MP///zD+AAAA/gAAAP4AAAD+AA",
"AA/gAAAP4AAAD+AAAA/gAAAF7////mAf//////JPsAAACvVPsAAACfVPsAAACfVPsAAACfVPsAAACfVPsAAACvUf//////UF7/////UAAAAACfUAAAAACvUAb/////IAb////mAP4AAAAAAP4AAAAAAP4AAAAAAP",
"4AAAAAAP/////5AP//////YP8AAABvkP4AAABfkP4AAABfkP4AAABfkP4AAABfkP4AAABfkP4AAABfkP4AAABfkf4B/gAAAHYB/gH+Af4B/gH+Af4B/gH+Af4B/gAAAI9wAACPcAAAAAAAAElAAACPcAAAj3AAAI",
"9wAACPcAAAj3AAAI9wAACPcAAAj3AAAI9wAACPcAAAj3AAAI9l////Nf//5wD+AAAAAAD+AAAAAAD+AAAAAAD+AAAANBD+AAAI/iD+AAB/4gD+AAb/MAD+AE/0AAD///9gAAD///+AAAD+AE/3AAD+AAT/YAD+AA",
"Bf9QD+AAAF/zH+AAH+AAH+AAH+AAH+AAH+AAH+AAH+AAH+AAH+AAH+AAD+AADf/zA9/zD/////////oAD/////////9wD/AAA/0AAF+gD+AAAvwAAE+gD+AAAvwAAE+gD+AAAvwAAE+gD+AAAvwAAE+gD+AAAvwA",
"AE+gD+AAAvwAAE+gD+AAAvwAAE+gD/////+QAP//////YA/wAAAG+QD+AAAAX5AP4AAABfkA/gAAAF+QD+AAAAX5AP4AAABfkA/gAAAF+QD+AAAAX5AD3////oAO//////Uf4AAAB/gf0AAABvgf0AAABvgf0AAA",
"Bvgf0AAABvgf4AAAB/gO//////UD3////4AP/////5AP//////YP8AAABvkP4AAABfkP4AAABfkP4AAABfkP4AAABfkP8AAABvkP//////YP/////5AP4AAAAAAP4AAAAAAP4AAAAAAP4AAAAAAK//////B/////",
"//CvUAAAD/CvQAAAD/CvQAAAD/CvQAAAD/CvQAAAD/CvUAAAD/B///////AK//////AAAAAAD/AAAAAAD/AAAAAAD/AAAAAAD/AD3///8Q7////xD+AAAAAf4AAAAB/gAAAAH+AAAAAf4AAAAB/gAAAAH+AAAAAf",
"4AAAAATf///+cA7/////8y/QAAAI9y/QAAAAAA7////+gATf////9AAAAAAH9x/QAAAH9w7/////9APf///+gA/gAAAP4AAAD+AAAA/gAAAP///zD///8w/gAAAP4AAAD+AAAA/gAAAP4AAAD+AAAA3///MD3//z",
"D+AAAAb5AP4AAABvkA/gAAAG+QD+AAAAb5AP4AAABvkA/gAAAG+QD+AAAAb5AP4AAABvkA3/////9gA9////+QBf0AAAAAr4DPcAAAA/4AP/EAAAz2AAn5AABv0AAB/zAA7zAAAH+wCPoAAAAN9S/yAAAABP2vgA",
"AAAAC//gAAAAAAL/UAAAL+AAAL/gAACfcM9QAC//cAAP8QX8AAn+/gAG+gAO8wH/PvYA30AAj5CPwH/gP9AAAv8e9QDvafcAAAv9/QAI/f8QAABP/2AAH/+wAAAA3+AAAJ/0AAAAB/gAAAH+AAAN+AAALvYC72AB",
"34AAP/QM+gAABP+/sAAAAG/8AAAAAI/+EAAABv6fwAAAT/ML+wAC/1AA35Ae+AAALvZPsAAACfZPsAAACfZPsAAACfZPsAAACfZPsAAACfZPsAAACfZPsAAACfY/sAAACfYf//////YF7/////YAAAAACfYAAAAA",
"CfUAb/////IAb////mAP//////kA//////+QAAAAAK/jAAAAA9+xAAAAB/9gAAAAG/0gAAAATvkAAAAAj+UAAAAAD//////5AP//////kAG/QJ/0DPIAzyAM8gf9EJ8wBf8QDPIAzyAM8gCf9AG/QA/gD+AP4A/g",
"D+AP4A/gD+AP4A/gD+AP4A/gD+AP4A/gD+AfwgH/wAD/AA/wAP8AC/oAHtAN9wD/AA/wAP8B/8AfwgB/6TAhAn36AAAAAAAAAAAAAAAAAAAAAAP7AAAAAAB/cAAAAAAL8wAAAAAAAAAAAAAAAAAAAAAAAAAAAAAf",
"/////5AB//////9QAAAAAAb4AAAAAABvkB//////+QH//////5Af4AAABvkA/gAAAG+QDf/////5AD3/////kAAAD/AAAAAAP7AAAAAAf3AAAAAAAAAAAAAAAAAAAAAAAAAAAAPf///+gA7/////9R/gAAAH+B/Q",
"AAAG+B//////+B//////+B/QAAAAAB/gAAAAAA7/////+APf////+Aj2DPIP4AAAAAAAAB/gH+Af4B/gH+Af4B/gH+Af4B/gAAAI9wAAAAAM8wAAAAAP8AAAAAAAAAAAAAAAAAAAAAAAAAAAA9////6ADv/////1",
"H+AAAAf4H9AAAAb4H9AAAAb4H9AAAAb4H9AAAAb4H+AAAAf4Dv/////1A9////+AAAAH9wAAAAAAvzAAAAAAD/AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAD+AAAAb5AP4AAABvkA/gAAAG+QD+AAAAb5AP4AAABvkA",
"/gAAAG+QD+AAAAb5AP4AAABvkA3/////9gA9////+QAAAAA/sAAAAAAAB/cAAAAAAAC/MAAAAAAAAAAAAAAAAAAAAAAAACz//////CAL///////8AP8AAAAAD/AP8AAAAAD/AP8AAAAAD/AP8AAAAAD/AP//////",
"//AP////////AP8AAAAAD/AP8AAAAAD/AP8AAAAAD/AP8AAAAAD/AP8AAAAAD/AAAADfEAAAAAAB/QAAAAAABfkAAAAAAAAAAAAAAAAAAAAAAA///////+AP///////gD/AAAAAAAA/wAAAAAAAP8AAAAAAAD/AA",
"AAAAAA//////8AAP//////AAD/AAAAAAAA/wAAAAAAAP8AAAAAAAD///////4A///////+AM8w/gP7AAAAAAD/AP8A/wD/AP8A/wD/AP8A/wD/AP8A/wD/AAAABPoAAAAAAACPYAAAAAAADPIAAAAAAAAAAAAAAA",
"AAAAAAAAACz//////CAN///////7AP8AAAAAH+AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP8AAAAAD+AN///////7ACz//////CAAAABPoAAAAAAACPYAAAAA",
"AADPIAAAAAAAAAAAAAAAAAAAAAAAAP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP8AAAAAD+AN///////7ACz//////CAA",
"C/1yAgAAABAo73AAAAAAAAAAAAAAAAAAAAAAAAAAAAD/////+QAP//////YA/wAAAG+QD+AAAAX5AP4AAABfkA/gAAAF+QD+AAAAX5AP4AAABfkA/gAAAF+QD+AAAAX5AAAAn9ggIAAAAAECjfgAAAAAAAAAAAAA",
"AAAAAAAAAA/7AAAAAP8A//kAAAAP8A//9gAAAP8A/0/0AAAP8A/wf+IAAP8A/wCf0QAP8A/wAM+wAP8A/wAB35AP8A/wAAL/YP8A/wAABP9P8A/wAAAG//8A/wAAAAn/8A/wAAAAC/8AAAT7P7AAAABPs/sAAAAA",
"AAAAAAAAAAAAAAAAAAAAAAAA/gAAAG+QD+AAAAb5AP4AAABvkA/gAAAG+QD+AAAAb5AP4AAABvkA/gAAAG+QD+AAAAb5AN//////YAPf////kAAAAA/g/wAAAAAA/g/wAAAAAAAAAAAAAAAAAAAAAAAP4AAAAAD/",
"AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP4AAAAAD/AP8AAAAAD+AN///////7ACz//////CAAAAAAT7AAAAAAT7AAAAAAAAAAAAAAAAAAAAAAT6",
"AAn////4AH////+hAK9QAAAAAK9AAAAAAK9AAAAAAK9QAAAAAH//////+gr/////+g/gD+AAAAVQD+AP4A/gD+AP4A/gD+AP4A/gBN/9MA///+AvYAjxL2AI8Q///+AE3/0wAAAAAAAAAAAAAAAAAAAAAAAAAAAA",
"AAAAAAAAAA/g3yn1D+DfKfUP//////wA///////AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAP///////9AP///////9AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAACP/////4AF//////+ACPYAAA",
"AAAAn2AAAAAAb//////5AG//////+QAAn2AAAAAAb//////5AG//////+QAAn2AAAAAAAI9gAAAAAABf//////gACf/////4BA4CAMQAAABYAA8A8w8NAAAAAE8ADwDzDw1iAAAAL/wAAABP+wB/+wAALv4gAJ/4",
"AB3/MAAAz/YL/1AAAAHf+/+AAAAAAv//sAAAAAAH//EAAAAAAv//sAAAAAHf+/+AAAAAv/YL/1AAAJ/4AB3/MAB/+gAALv4gH/wAAABP+wACv/////+xAM///////6AP9QAAAAf+AP9QAAAAf/AP9QAAAAf/AP9Q",
"AAAAf/AP9QAAAAf/AP9QAAAAf/AP9QAAAAf/AP9QAAAAf/AP9QAAAAf+AM///////6ACz/////+xAAQNeQALEgAAIAAEAAAEAAAAAAAhAAMA9gMLAAAAACIABQD2BQoRAAAAIwAJAPYJCioAAAAkAAgA9QgNVwAA",
"ACUACwD2CwuLAAAAJgAJAPYJC8gAAAAnAAMA9gMK+gAAACgABAD2BA0JAQAAKQAEAPYEDSMBAAAqAAUA9gUKPQEAACsACAD4CAhWAQAALAADAP4DBHYBAAAtAAUA+wUFfAEAAC4AAwD+AwOJAQAALwAF//UHDY4B",
"AAAwAAkA9gkLvAEAADEABQD2BQruAQAAMgAHAPYICgcCAAAzAAcA9gcLLwIAADQACQD2CQpWAgAANQAHAPYIC4MCAAA2AAgA9ggLrwIAADcACAD2CArbAgAAOAAIAPYICwMDAAA5AAgA9ggLLwMAADoAAwD5Awhb",
"AwAAOwADAPkDCWcDAAA8AAgA+AgIdQMAAD0ACAD5CAeVAwAAPgAIAPgICLEDAAA/AAcA9gcL0QMAAEAADQD2DQ34AwAAQQAK//YLCk0EAABCAAoA9goKhAQAAEMACQD2CQu2BAAARAALAPYLCugEAABFAAkA9gkK",
"HwUAAEYACAD2CApMBQAARwAKAPYKC3QFAABIAAsA9gsKqwUAAEkABAD2BAriBQAASgAH//YIC/YFAABLAAkA9goKIgYAAEwACAD2CApUBgAATQAMAPYMCnwGAABOAAsA9gsKuAYAAE8ACwD2CwvvBgAAUAAJAPYJ",
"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",
NULL };
static const char *const hr_sky_b64[] = {
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQgWBQgXBQgXBQgXBQgXBQkXBQkXBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkXBQkXBQgXBQgXBQgXBQgXBQgXBQgWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcWBQcWBQcWBQcWBQgWBQgXBQgXBQgXBQgXBQkXBQkYBQkYBQoYBQoYBQoZBQoZBQoZBQsZBQsZBQsZBQsZBQsZBQsZBQoZBQoZBQoZBQoYBQoYBQkYBQkYBQkYBQkXBQgXBQgXBQgXBQgXBQgWBQcWBQcWBQcW",
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcWBQcWBQgWBQgXBQgXBQgXBQkXBQkYBQkYBQoYBQoZBQsZBQsZBQsaBQwaBQwaBQwaBQ0bBQ0bBQ0bBQ0bBQ0bBQ0bBQwaBQwaBQwaBQwaBQsZBQsZBQoZBQoYBQoYBQkYBQkYBQkXBQgXBQgXBQgXBQgXBQgW",
"BQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcWBQcW",
"BQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcX",
"BQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcX",
"BQgXBQgYBQgYBQgYBQkYBQkZBQoZBQoaBQsaBQsaBQwbBQwbBQ0cBQ4cBQ4dBQ4dBQ8eBg8eBg8eBg8eBg8eBg8eBg8eBQ8eBQ4dBQ4dBQ4dBQ0cBQ0cBQwbBQwbBQsaBQsaBQoaBQoZBQkZBQkZBQkYBQgYBQgY",
"BQgYBQgYBQgXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcX",
"BQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcX",
"BQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQgY",
"BQgYBQgYBQkZBQkZBQoZBQoaBQsaBQsbBQwcBQ0cBg4dBg8eBg8eBhAfBhAfBhEfBhIgBhIgBhIgBhIgBhIgBhIgBhIgBhIgBhEgBhEfBhAfBhAeBg8eBQ4dBQ4dBQ0cBQwbBQwbBQsaBQsaBQoaBQoZBQkZBQkZ",
"BQkYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgXBQgXBQgXBQgXBQgXBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgXBQgXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcX",
"BQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcX",
"BQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcXBQcYBQcYBQgYBQgY",
"BQgZBQkZBQkZBQoaBQsbBgsbBgwcBg0dBg4eBg8eBhAfBhEgBhIhBhMhBhQiBhQjBhUjBhUjBhYkBhYkBhYkBhYkBhUjBhUjBhUjBhQiBhMiBhMhBhIgBhEgBhAfBhAeBQ8eBQ4dBQ0cBQ0cBQwbBQsaBQsaBQoa",
"BQoZBQkZBQkZBQkZBQkYBQkYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQkYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgXBQcXBQcXBQcXBQcX",
"BQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgY",
"BQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgZBQgZBQgZBQkZBQkaBQka",
"BgobBgobBgscBgwdBg0dBg4eBg8fBhAgBhEhBhIiBhQjBhUkBhYlBxcmBxgmBxknBxonBxooBxsoBxsoBxsoBxsoBxooBxooBhonBhgmBhgmBhclBhYkBhUkBhQjBhMiBhIhBhEgBhAfBQ8fBQ8eBQ4dBQ0dBQwc",
"BQwcBQsbBQsbBQsbBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQsbBQsbBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQoaBQkaBQkZBQkZBQkZBQkZBQkZBQkZBQgZBQgY",
"BQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgY",
"BQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgZBQgZBQgZBQgZBgkaBgkaBgkaBgobBgob",
"BgscBgwdBgweBg4fBw8gBxAhBxEiBxMjBxUkBxYlBxcmBxknBxopBxwpBx0rBx4rBx8sBx8sByAtByAtByAtByAtByAsBx8sBx8rBx4rBx0qBxwpBhsoBhknBhgmBhclBhYkBhUjBhQiBhMhBhIgBhEfBRAfBQ8e",
"BQ8dBQ4dBQ0cBQ0cBQ0cBQwbBQwbBQwbBQwbBQwbBQwbBQwbBQwbBQwbBQwbBQwbBQwcBQ0cBQ0cBQ0cBQ0cBQ0cBQ0cBQ0cBQ0cBQ0cBQwcBQwbBQwbBQwbBQsbBQsbBQsaBQsaBQoaBQoaBQoZBQoZBQkZBQkZ",
"BQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgY",
"BQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgYBQgZBQgZBQgZBggZBggaBgkaBgkaBgkbBgkbBgocBgocBwsd",
"BwweBw0fBw4gBxAhBxEiBxIkCBQlCBYmCBcoCBkpCBsrCB0sCB4tCCAuCCEvCCMwCCQwCCUxCCUxCCYyCCYyCCYxCCUxCCUwByQwByMvByIuByEtByAsBx4rBx0qBxwoBhonBhkmBhclBhYkBhUjBhQiBhMhBhIg",
"BhEgBhAfBRAfBQ8eBQ8eBQ8dBQ4dBQ4dBQ4dBQ4dBQ4dBQ4dBQ4dBQ4dBQ4dBQ4dBQ8dBQ8eBQ8eBQ8eBQ8eBQ8eBQ8eBQ8eBQ8eBQ8eBQ8eBQ4dBQ4dBQ4dBQ0cBQ0cBQ0cBQwbBQwbBQsbBQsaBQsaBQoaBQoa",
"BQkaBQkaBQkaBQkaBQkZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZ",
"BQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgaBQgaBQgaBggaBggbBggbBgkbBgkcBgkcBwkdBwodBwoeBwsfBwsgCAwh",
"CA0iCA8jCBAkCBElCBMnCRUoCRcqCRkrCRstCR0uCR8wCSExCSMzCSU0CSc1CSg2CSk3CSo3CSs4CSs4CCs4CCs4CCs3CCs3CCo2CCk1CCg0CCYzByUyByMwByIvByAuBx8sBx0rBxwqBhooBhknBhcmBhYlBhUk",
"BhQjBhQjBhMiBhIhBhEhBhEhBhEgBhEgBhAgBhAgBhAgBhAgBhAgBhEgBhEgBhEhBhEhBhEhBhEhBhIhBhIhBhIhBhIhBhIhBhIhBhEhBhEhBhEhBhEgBhAgBRAgBQ8fBQ8fBQ4eBQ4eBQ0dBQ0dBQwcBQwcBQsc",
"BQoaBQoaBQkaBQkaBQkaBQkaBQkaBQkZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZ",
"BQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgZBQgaBQgaBQgaBggaBggbBggbBggbBgkcBgkcBwkcBwkdBwoeBwofCAofCAsgCAwhCAwiCQ4j",
"CQ8lCRAmCRInChQpChYrChgsChouChwwCx8yCyEzCyM1CyY3Cyg4Cio6Ciw7Ci48Ci88CjA9CjE9CTI+CTI9CTI9CTE9CTE8CTA7CS86CC45CCw4CCs3CCk1CCg0CCYyByQxByIvByEuBx8sBx0rBxwqBhspBhkn",
"BhgnBhcmBhYlBhUlBhUkBhQjBhQjBhQjBhQjBhQjBhQjBhQjBhQjBhQjBhQjBhQjBhUkBhUkBhUkBhUkBhUkBhUkBhUkBhUkBhUkBhUkBhUkBhQjBhQjBhMiBhMiBhIhBhEhBhEgBRAgBQ8fBQ8fBQ4eBQ4eBQ0d",
"BgsbBgsbBgobBgobBgobBgoaBgkaBgkaBgkaBgkaBgkZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggZBggaBggaBggaBggaBggaBggaBggaBggaBggaBgga",
"BggaBggaBggaBggaBggaBggaBggaBggaBggaBggaBggaBggZBggZBggZBggZBggZBggaBggaBggaBggaBggaBggaBggaBwgbBwgbBwgbBwkcBwkcBwkcCAkdCAkeCAoeCQofCQogCQshCgsiCgwjCg0kCw4lCw8n",
"DBEoDBIqDBQsDBYtDRgvDRsxDR0zDSA1DSI3DSU5DSg7DSo8DS0+DS8/DTFADDNCDDVCDDZDDDdDDDhEDDhDCzhDCzhDCjdCCjZBCjVACjQ/CjM9CTE8CS86CS05CSs3CSo2CSg0CCYyCCQxCCIvCCEuCB8tCB4s",
"CB0qBxspBxsoBxkoBxknBxgnBxgmBxcmBxcmBxcmBxcmBxcmBxcmBxgmBxgmBxgnBxgnBxknBxknBxknBxkoBxkoBxkoBxkoBxknBxknBxgnBxgmBxcmBxcmBxYlBxUkBxQkBxQjBxMiBxIhBxEhBhEgBhAgBhAg",
"BgwdBgwdBgwdBgsdBgscBgscBgocBgocBgobBgkbBgkbBgkbBgkbBgkaBggaBggaBggaBggaBggaBggbBggbBggbBggbBggbBggbBggbBgkbBgkbBgkbBgkbBgkbBgkbBgkbBgkbBgkcBwkcBwgcBwgcBwgcBwgc",
"BwgcBwgcBwgcBwgcBwgcBwgcBwgbBwgbBwgbBwgbBwgbBwgbBggbBggbBggbBggbBwgbBwgbBwgbBwgcBwgcBwgcBwkcBwkdBwkdCAkdCAkeCAkfCQkfCQogCQohCgoiCgsjCwskCwwlDAwmDA4nDQ8pDRAqDREs",
"DhMuDhQvDhYxDxkzDxs1Dx43DyA6DyM8DyY+DylADyxBDy9DDzJFDzRGDjZIDjlJDjpKDjxKDT1KDT5LDT5KDT5KDD5KDD5JDD1IDDxHCzpFCzlECjdCCjZBCjQ/CjI9CTA8CS46CSw4CSo3CSg1CSY0CCUyCCMx",
"CCIwCCAvCB8uCB4tCB4sCB0rCBwrCBwrCBwrCBwqCBwrCBwrCBwrCBwrCB0rCB0rCB0sCB4sCB4tCB4tCB4tCB4tCB4tCB4tCB4tCB4sCB0sCB0rCBwrCBsqBxopBxooBxgoBxcnBxYmBxUlBxUlBxQkBxMjBxMj",
"Bg8fBg8fBg4fBg4eBg0eBg0dBgwdBgwdBgscBgscBgscBgobBgobBgobBgobBgobBgobBgobBgobBgobBgobBgobBgocBgocBgocBgocBgocBgocBgocBgocBwocBwocBwocBwodBwodBwodBwodBwodBwodBwod",
"BwodBwodBwodBwodBwodBwodBwodBwodBwocBwocBwocBwkcBwkcBwkcBwkcBwkcBwkcBwocBwodBwodBwodCAodCAoeCAoeCAofCQofCQsgCQshCgsiCgsjCwwkCwwlDA0mDQ0nDQ4pDg8qDhArDxEtDxIvEBQx",
"EBYzERc1ERo3ERw5Eh87EiI9EiVAEihCEitEEi5GEjFIETRKETdLETpNEDxOED9PEEFQD0JQD0NRDkVRDkVRDkVQDUVQDUVPDURODENMDEJLDEBKDD9ICz1HCztFCjlDCjdBCjU/CjM+CTE8CS86CS05CSs3CSo2",
"CSg0CSczCCYyCCUyCCQxCCMwCCIwCCIvCCIvCCIvCCIvCCIvCCIvCCIvCCMwCCMwCCMwCCQxCCQxCCQxCCUxCCUyCCUyCCUxCCQxCCQxCCMwCCMwCCIvCCEuCCAuCB8tCB4rCB0rBxwpBxooBxkoBxgnBxcmBxcm",
"BxIhBxEhBhEhBhAgBhAgBg8fBg4eBg0eBg0dBgwdBgwdBgscBgscBgscBgscBgocBgocBgocBgocBgocBgocBgscBgsdBgsdBgsdBgsdBgsdBwsdBwseBwseBwseBwseBwseBwseBwseCAseCAsfCAsfCAsfCAof",
"CAofCAofCAofCAofCAofCAoeCAoeCAoeCAoeCAoeCAoeCAoeCAoeCAoeCAoeCAoeCAoeCAoeCAoeCAoeCAofCQofCQogCQshCQshCgsiCgsjCwwkCwwlDAwmDQ0nDQ0oDg4qDw8rDw8tEBAvEREwEhIyEhQ0ExY2",
"Exg4FBo7FBw9FB8/FCJBFSREFShGFStIFS5LFDJMFDVPFDhQEztSEz5TE0FVEkNWEkVWEUdXEUlXEEpXD0tXD0tWDktWDktVDkpTDUlSDUhRDUdQDEVODENMDEJKC0BJCz5HCztFCjlDCjdBCjVACjQ+CjI9CTA7",
"CS46CS04CSw3CSs3CSo2CSk1CSg1CSg0CSg0CSg0CSg0CSg0CSg0CSg0CSk1CSk1CSk1CSo2CSo2CSo2CSs3CSs3CSs3CSs3CSo2CSo2CSk1CSk1CSg0CSYzCCUyCCQxCCMwCCEvCCAuCB8tCB4sCB0rBxwqBxsp",
"BxUlBxQkBxQkBxMjBxIjBxEiBhAhBhAhBg8gBg4fBg0fBg0eBgweBgweBgweBgseBgseBgseBgseBgsfBgsfBgwfBgwfBgwgBwwgBwwgBwwgBwwgBwwhBwwhBwwhCAwhCAwhCAwiCAwiCAwiCAwiCQsiCQsiCQsi",
"CQsiCQsiCQsiCQsiCQsiCQsiCQsiCQshCQshCQshCQshCQohCQohCQohCQohCQohCQohCQshCQshCQsiCQsiCgsjCgsjCgskCwwlDAwmDAwnDQ0oDQ0pDg0rDw4sDw8uEA8vERAxEhEzExI1FBM3FBU5FRY7FRg9",
"FhpAFxxCFx9EGCFHGCRJGCdMGCtOGC5QGDFSGDVUFzhWFzxYFj9aFkJbFUVcFEddFEpeE0xeE05eEk9eEVBeEVBdEFBcD1BbD1BaDk9ZDk5YDU1WDUtUDUpTDEhRDEZPDERNDEJMC0BKCz5ICjxGCjpECjhDCjZC",
"CjVACjM/CjI+CTE9CTA8CS87CS87CS47CS46CS46CS46CS46CS47CS47CS87CS88CTA8CTA8CTA9CTE9CTE9CTE9CTE9CTE9CTE9CTA8CS88CS87CS46CSw5CSs4CSo3CSk2CSc0CCUzCCQyCCMxCCIwCCEvCCAu",
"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",
"CS06CSw5CSs4CSk3CSc2CCU1CCMzCCEyCB8xCB4wCBwvCBsuCBotCBgtCBgtCBctCBcuCBcuCBcvCBcwCBgxCRgxCRgyCRgzCRgzCRk0Chk0Chk1Cxk2DBk2DBk3DRg3DRg3Dhg4Dhg4Dxc5EBc5EBc5ERc5EhY6",
"EhY6EhU5ExU5ExQ5ExQ5ExQ4ExM4ExM4ExM3ExM3ExI2ExI2ExI2ExI2ExI2ExI2ExI2FBI3FBI3FBI4FRM5FRM6FhM8FxQ9GBQ/GRVBGhZCGxZFHBdHHRhJHhhMHxlOIRpRIhtTIxxWJB1YJh9bJyBdKCJgKCNi",
"KSVlKihnKippKixsKy9uKzJwKzVyKjh0Kjt1KT52KUJ3KEV5J0h5Jkt6JE56I1F6IlR6IFZ5H1l5Hlp4HFx3G152GV91GGB0F2ByFmFxFWFwFGFuE2FsEmBrEmBqEV9oEF5nD11lD1xkD1tiDlphDlhgDldeDlZd",
"DlVcDVRbDVNbDVJaDVFZDVFZDVBYDVBYDVBYDVBYDVBYDVBYDVBYDVBZDVFZDVFZDlFaDlJaDlJbDlJbDlNbDlNbDlNbDlNbDlJbDVJaDVFZDVBZDU9YDU5WDUxVDUtUDElSDEdRDEZPDERODENNC0FLC0BKCz9J",
"CjNBCjJACTA/CS89CS08CSs7CSg5CSY4CSQ2CCI1CCA0CB80CB4zCB0zCBwzCBs0CBs0CRs1CRs1CRs2CRs3CRw4CRw5Chw6Ch06Ch07Cx08DB08DB09DR0+DR0+Dhw+Dxw/Dxw/EBtAERtAEhtBExpBExpBFBlB",
"FBlBFRhBFRhBFRdBFhdBFhdAFhZAFhY/FhU/FhU+FhU+FhQ+FhQ9FhQ9FhQ9FhQ9FhQ+FxQ+FxQ/GBU/GBVBGRVCGRZDGhZFGxdHHBdJHRhLHhhNHxlPIRpSIhtUIxxXJB1ZJh5cJx9eKCBhKSFjKiJmKyRoLCVq",
"LSdtLilvLixxLi5zLjB1LjN3LjV5Ljh6Ljt8LT59LEJ+K0R/Kkh/KUp/KE5/JlB/JVN/JFV+Ilh+IFp9H1x8HV17HF95GmB4GWF3GGJ1FmJ0FWJyFGJxE2JvE2JuEmJtEWFrEWBqEF9pEF9nD15mD11lD1xkD1tj",
"DlpiDllhDlhhDlhgDldfDlZfDlZfDlZfDlVfDlVfDlVfDlZfDlZfDlZfDlZgDldgDldhDldhDlhhD1hhD1hiD1hiDlhiDlhhDlhhDldhDldgDlZfDlVeDlRdDlJcDVFaDU9ZDU5XDUxWDUpVDElTDEhSDEZRDEZQ",
"CzpGCzhFCzZECzVDCjJBCjBACi4+Cis9Cik8Cic7CiU6CiM5CiI5CiE4CiA5Ch85Ch86Ch86Ch87Ch88Ch89CyA+CyA/CyBADCFBDCFCDSFDDSFDDiFEDiFEDyFFECBGESBGEiBHEh9HEx9IFB5IFR5IFh1IFx1J",
"FxxJGBxJGBtIGRpIGRpIGRlHGRlHGRhGGRhGGRhFGRdFGRdEGRdEGhdEGhZEGhZEGhZEGhdFGxdGGxdHHBdIHRhJHRhKHhlMHxlOIBpQIRtSIhtUJBxXJR1ZJh1cJx5eKR9hKiBjKyFmLCJoLSNqLyRtLyZvMChx",
"MSl0Mit1Mi14Mi95MjF7MjN9MjZ+MjiAMTuBMT6CMEGCL0ODLkaDLUmDK0yDKk+DKVGCJ1SCJVaBJFiAIlp/IFx+H158HV97HGB5GmF4GWJ3GGN1F2N0FWNyFWNxFGNwE2NuEmJtEmJsEmFrEWFqEWBpEF9oEF9n",
"EF5nEF1mEF1lD1xlD1xkD1tkD1tkD1tkD1tkD1tkD1tkEFtkEFtkEFtlEFtlEFxmEFxmEFxmEF1mEF1nEF1nEF1nEF1nEF1nEF1mEFxmEFxlD1tlD1pkD1liD1hhD1dgD1VfDlRdDlJcDlFaDk9ZDk5YDU1XDUxW",
"DEBMDD5LDDxKDDtJCzhHCzZGCzNECzFDCy5CCyxACypACyg/Cyc/CyU/CyU/CyQ/CyRACyNBCyNCCyRDDCREDCRFDSVGDSVHDSVIDiZJDiZKDyZKDyZLECVMESVNEiVNEyVOFCROFCRPFSNPFiNPFyJQGSFQGSFQ",
"GiBQGx9QGx9QHB5QHB1PHR1PHRxOHRxOHRtNHRpNHRpMHRpMHRlMHhlLHhlLHhlMHhlMHhlNHxlNHxpOIBpPIBpRIRtSIhxUIxxWJB1YJR1aJh5cKB9eKR9hKiBjKyFmLCJoLiNqLyRtMCVvMSZxMid0Myh2NCl4",
"NSt6NSx8NS59Ni9/NjKANjOCNjaDNjiENTqFNT2GND+GM0KHMkSHMUeHL0qHLkyGLE+GK1GFKVSEJ1aDJViCJFqBIlx/IF19H198HWB7G2F5GmJ4GWJ2GGN1F2NzFmNyFWNxFGNwFGNvE2NuE2NtEmJsEmJsEmJr",
"EmFqEmFqEWBpEWBpEWBpEV9pEV9pEV9pEV9pEV9pEV9pEV9pEl9pEl9qEmBqEmBqEmBrEmFrEmFsEmFsEmFsEmFsEmFsEmFsEmFrEmFrEWBqEWBpEV9pEF5oEF1mEFtlEFpkD1liD1hhD1ZgD1VfD1ReDlNcDlJc",
"DUZTDURSDUNRDUFQDT5ODDxNDDlLDDZKDDRJCzJICy9HCy5GCyxGCytGDCpHDClHDChIDChJDShKDSlLDSlMDSlODipPDipQDipRDypSDytTECtTECtUESpVEipVEypWFClWFSlXFihXFyhYGCdYGSZZGiVZGyVZ",
"HCRZHSNZHiJZHiJYHyFYHyBYICBXIB9XIB5WIB5WIB1VIB1VIB1VIRxUIRxUIRxUIRxVIhxVIhxWIx1XIx1YJB1ZJR5bJR5dJh9fKCBgKSBiKiFlKyJnLCJpLSNrLyRuMCVwMSVyMiZ1Myd3NCh5NSl7Nip9Nit+",
"NyyAOC2COC+DODCEOTKGOTOHODWIODeJODmJNzyKNj6KNUCLNUOLNEWLMkeKMUqKL0yJLU+ILFGIKlOGKFWFJleEJVmDI1uBIVx/H15+Hl98HGB7G2F5GmJ4GWJ3GGN1F2N0FmNzFWNyFGRyFGRxFGRwE2RvE2Rv",
"E2NvE2NuE2NuEmNuEmNuEmNuEmNuEmNuEmNuEmNuEmNuEmNvE2NvE2NvE2NwE2RwE2RwE2RxE2RxE2RxE2VxE2VxE2VxE2VxE2RxEmRwEmRwEmNvEmNuEmJtEWFsEWBrEF9qEF1pEFxnEFtmD1plD1lkD1hjD1di",
"DkxZDktYDklXDUdWDURVDUJTDT9SDTxQDTpPDTdODTVODTNNDTFNDTBNDS9ODS5ODS5PDS1QDS5RDi5TDi5UDi5VDi9WDy9XDzBYEDBZEDBaETBbEjBcEzBdEy9dFC9eFS5eFi5fGC1fGS1gGixgGythHCphHSlh",
"HihhHyhhICdhISZgISVgIiRgIiNfIyNfIyJeIyJeIyFdJCFdJCBcJCBcJCBcJCBcJSBdJSBdJSBeJiBfJiBgJyFhKCFjKSJkKiJmKyNoLCNqLSRsLiVuLyZwMCZzMSd1Mih3NCh5NSl7Nip9Nit/NyyBOCyCOS2E",
"OS6FOi+GOjCHOzGIOzKJOzOKOzWLOjeLOjmMOjqNOTyNOD6NN0CNNkONNUWNM0eMMkmLMEyKL06KLVCJK1KHKVSGJ1aEJliDJFqBIluAIFx+H159HV97HGB6G2B4GmF3GWJ2GGN1F2N0FmN0FWRzFWRzFWRyFGRy",
"FGVyFGVyFGVyFGVxE2VxE2VyE2VyE2VyE2VyE2VyFGZzFGZzFGZzFGZzFGZ0FGZ0FGZ0FGd1FGd1FGd1FGd1FGd1FGd1FGd1E2d1E2d0E2d0E2ZzE2ZzEmVyEmRxEmRwEmNvEWJtEWFsEGBrEF9qEF5pEF1oEF1o",
"DlNfDlFeDk9dDk1cDkpbDkhaDkVYDkNXDkBWDj1VDjtVDjlUDjdUDjZVDjVVDjRWDjRXDjNYDjNZDzRaDzRcDzRdDzVeEDVfEDVgETZhEjZiEjZjEzZkFDZkFDVlFTVmFjRmGDRnGTNnGjJoGzFoHTBoHjBpHy9p",
"IC5pIS1pIixoIytoJCpoJClnJShnJSdmJSdmJiZlJiVlJiVkJiRkJyRkJyRkJyRkJyRkKCRlKCRmKSRmKSRoKiVpKyVqKyZsLCZtLSdvLihxLyhzMCl1MSl3Mip5NCt7NSt9Nix/Ni2BNy2COC6EOS6FOi+HOi+I",
"OzCJOzCKOzKKPDKLPDOMPDSNPDWNPDeNOziOOzmOOjuOOj2OOT+OOEGON0OONkWNNEeNM0mMMUuLME6KLk+JLFGIKlOGKVWFJ1eDJVmCI1qAIVt+IF19Hl57HV96G2B5GmF4GmJ3GWJ2GGN2F2R1FmR1FmV0FmV0",
"FWZ0FWZ0FWZ0FWd0FWd0FWd1FWd1FWd1FWh2FWh2FWh2FWh3FWh3FWh3FWl4FWl4FWl4FWl4FWl5FWl5FWp5FWp5FWp5FGp5FGp4FGp4FGl4FGl3E2l3E2h2E2h1E2d0EmZzEmZyEmVxEmRwEWRvEWNuEGJtEGJt",
"D1hmD1ZlD1RkD1JjD1BiD01hD0tgDkhfDkVeDkNdDkBdDj9cDj1dDztdDzpeDzlfDzlgDzlhDzliEDljEDlkEDlmEDpnETpoEjppEjtqEjtrEztsFDtsFDptFTptFjpuGDlvGTlvGjhwGzdwHTZwHjVxHzRxIDNx",
"ITJxIzFxJDBxJC9xJS5wJi5wJixvJytvKCtuKCpuKCltKSltKShtKShtKShtKidtKidtKidtKyduKyhvLChwLChxLSlyLil0Lyp2MCp3MCt5MSx7Mix9NC1/NC2ANS6CNi6ENy+FOC+HOS+IOjCKOjCKOzGLOzGM",
"OzGNPDKOPDKOPDOPPDOPPDSPPDWPPDWPPDeQPDiQOzmQOzuQOjyQOj6QOUCPN0KPNkSPNUaONEiNMkqNMEyLL06KLU+JK1GHKlOFKFWEJlaDJFiBIll/IVp+H1x9Hl17HV56HF95G2B5GmF4GWJ4GWN4GGR4F2V4",
"F2V4F2Z4FmZ4Fmd4Fmd4Fmd5Fmh5Fmh5Fml6Fml6Fml6Fml7Fml7Fml8Fml8Fmp8Fmp9Fmp9Fmp9Fmp9Fmp9Fmp9FWp9FWp9FWp9FWp9FWp8FWp8FGp7FGp6FGp5E2l5E2l4E2h3Emd2Emd1EmZ0EmZ0EmVzEWVy",
"EFxsEFtrEFlqEFdpD1RoD1JnD09mD01mD0plD0hkD0VkD0NkD0JkD0BkED9lED5mED5nED5oED1pET5rET5sEj5tEj9uEj9vEz9wEz9xE0ByFEBzFT90FT90Fj91GD91GT52Gj12Gzx3HDx3HTt3Hzp4IDl4ITh4",
"Izd4JDZ4JTV4JjR4JjJ3JzF3KDF3KTB2KS92Ki51Ki11Ki11Kyx0Kyx0Kyt0LCt0LCt1LSt1LSt1Lit2Lix3Lyx4Lyx5MC17MS18MS5+Mi5/My+BNC+DNTCENTCGNjGHNzGJODKKOTKLOTKMOjKNOjOOOzOPOzOP",
"PDOPPDOPPDOQPDOQPDOQPTSQPTSQPDWQPDWQPDeQPDiQPDmQOzqQOzuQOj2QOT+POECPN0KPNkSONUaNM0iMMUqLMEyKLk2ILE+HKlGFKVKEJ1SDJVWBJFd/Ilh+IFp9H1t8Hlx7HV16HF96G2B5GmB5GmJ5GWN5",
"GWR5GWV6GGV6GGZ6GGd7GGd7GGd8F2h8F2l9F2l9F2l+F2l+F2l/F2l/F2p/F2qAF2qAF2qAF2qAF2qAF2qAF2qAFmqAFmqAFmuAFmuAFmt/FWt/FWt+FWt+FGp9FGp8FGp7E2p7E2l6E2l5E2l5Emh4Emh3Emh3",
"EGBxEF5wEF1vEFtvEFluEFZtEFRtEFFsEE9rEExrEEprEEhrEEZrEEVsEURsEUNtEUJuEkJvEkJxEkJyEkJzE0N0E0N1E0R2FER3FER4FER5FUR6FUR6FkR7F0N7GEN8GUJ8GkJ9G0F9HUB+Hj9+Hz9+ID1/Ijx/",
"Izt/JDp/JTl/Jjh+KDd+KDZ+KTV9KjR9KjN9KzJ8KzF8LDF7LDB7LTB7LS97Li97Li97Li98Ly98Ly99MC9+MDB/MTCAMTCBMjGCMzGEMzKFNDKHNTOINTOJNjSLNjSMNzSNODWOOTWPOTWQOjWQOjWQOzWROzSR",
"OzSROzSRPDSQPDSQPDSQPDSQPDSQPDSPPDWPPDWPPDaPPDePOziPOzmPOzqPOjuPOT2POT+PN0GONkKONUSNNEaMMkiLMEmJL0uILU2GK06FKlCEKFGCJlOBJVSAI1Z+Ild+IVl9H1p8Hlt7Hl17HV57HF97G2B7",
"G2F7GmN8GmR8GmV9GmV9GWZ+GWd+GWd/GWd/GWiAGWiBGWmBGWmBGWmCGGmDGGmDGGmDGGmDGGmDGGqEGGqEGGqEGGqEGGqDF2qDF2qDFmuDFmuCFmuCFWuBFWuAFWuAFGt/FGt+FGp+E2p9E2p8E2p8E2p7E2p7",
"EWN3EWF2EWB2EV51EVx1EVp0EVh0EVVzEVNzEVBzEk9zEk1zEktzEkp0Ekh0Ekd1E0d2E0d3E0Z5E0Z6E0d7FEd8FEd9FEd+FUh/FUiAFUiAFkiBFkiCF0iCGEeDGUeDGkaDG0aEHEWEHUSEHkSFH0OFIUKFIkGG",
"I0CGJD+GJj2GJzyFKDuFKTqFKjmFKjiEKzeELDaELDaDLTWDLTSDLjSCLjSCLzOCLzODLzODMDOEMDOEMDOFMTSGMTSHMjSIMzWJMzWKNDWLNDaNNTaONTePNjeQNjeRNziSNziSODiTOTiTOTeUOTeUOjeUOjaT",
"OjaTOjWSOzWSOzWROzSROzSQOzSQOzSQOzSPOzSPOzSPOzWPOzaPOzePOziPOjmPOjqPOTyPOT2PNz+PN0CONkKNNESMM0WLMUeKMEiJLkqHLEyGK02FKU+EKFCCJlKBJVOAJFV/IlZ/IVh+IFl+H1t+Hlx+Hl5+",
"HV9/HWB/HGF/HGOAG2SAG2SBG2WCGmaDGmaDGmeEGmeEGmeFGmeFGmiGGWiGGWiGGWiHGWiHGWmHGWmHGWmHGWmHGWmHGGmHGGqHGGqGGGqGF2qGFmqFFmqFFmuEFWuEFWuDFWuDFGuCFGuBFGuBFGuAE2uAE2t/",
"EmV7EmR7EmJ7EmF6El96El16Elt5Elh5ElZ5ElR5ElJ5E1B5E096E056E0x7E0t8FEt9FEp+FEp/FEqAFUqBFUqCFUqDFUuEFUuEFkuFFkuFFkuGF0uHGEuHGUuHGUqIGkqIG0mIHEmJHUiJHkeJH0aKIEWKIkSL",
"I0SLJEOLJUGLJkCLKD+KKT6KKj2KKjyKKzuJLDqJLDqJLTmJLjmILjiILzeILzeILzeJMDeJMDeJMDeKMTeKMTeLMTiMMjiNMjiOMzmPMzmQNDmRNDqRNTqSNTqTNTqUNjqVNjqVNzqVNzqVNzqVODmVODmVODmU",
"ODiUOTeSOTeSOTaROTWQOTSPOjSPOjSOOjOOOjONOjONOjSNOjSNOzWOOjaOOjeOOjiOOjmOOTqOOTuOOD2ONz6NNkCMNUKMNEOLMkWKMUaJL0iHLUmGLEuFK0yEKU6DKE+CJlGBJVOAJFSAI1aAIleAIVmAIFqA",
"H1yAH12BHl+BHmCCHWGDHWKEHGOEHGSFHGWFG2WGG2aHG2aHG2aIGmaIGmeJGmeJGmeJGmeKGmeKGmeKGmeKGWeKGWiKGWiKGWiJGGmJGGmJGGmIGGqIF2qIFmqHFmqGFmqGFWuGFWuFFWuFFGuEFGuEFGuDFGuD",
"E2eAE2aAE2V/E2R/E2J/E2B/E15/E1x/E1p/E1h/E1Z/FFR/FFOAFFGAFFCBFFCCFU+DFU+EFU6FFU6FFk6GFk6HFk6IFk6IFk+JF0+JF0+KGE+KGE+KGE6LGU6LGU6LGk2MG02MHEyMHUyNHkuNH0qOIEqOIUmO",
"I0iPJEePJUaPJkWPJ0SPKEOPKUKOKkGOK0COKz+OLD+OLT6NLj2NLj2NLjyNLzyNLzyNLzyOMDyOMDyOMDyPMTyQMTyQMT2RMT2RMj2SMj6TMz6UMz6VMz6VND+WND+WND+XNT6XNT6XNT6XNT6WNj2WNjyVNjuV",
"NjuUNjqSNjmRNjiQNzePNzaONzWNNzWMODSMODSLODSLOTSLOTSLOjSLOjWMOjWMOjaMOjeNOjmNOTqNOTuNODyNNz2MNj+MNUCLNEKLM0OKMUWJMEaHL0eGLUmFLEuFKkyEKU6DKFCCJlGCJVOCJFWCI1aCIliC",
"IVqDIVuDIF2EH16EH2CFHmGGHmKGHmOHHWSIHWSJHWWJHGWKHGWKG2aLG2aLG2aLG2aMG2aMGmaMGmeMGmeMGmeMGmeMGmeMGWiMGWiMGWiLGGmLGGmLGGqKF2qKFmqJFmuJFmuIFWuIFWuHFWyHFWyHFGyGFGyG",
"E2iFE2eEE2aEE2WEE2SEFGKEFGCEFF6FFFyFFFuFFFmFFVeGFVaGFVSHFlOIFlKIFlKJFlGKF1GKF1GLF1CMF1CMGFCNGFCNGFCNGFCOGFCOGFCOGFCOGVCPGVCPGVCPGlCPG0+QG0+QHU6QHk6RH02RIEySIUyS",
"IkuSI0qSJEqTJUiTJkeTKEeTKUaTKUWTKkSTK0OTK0OSLEKSLUGSLUGSLkCSLkCSL0CSL0CTL0CTL0CTMECUMECUMECVMECVMUGWMUGXMUGXMUGYMUKYMkKZMkKZMkKaM0KaM0KaM0GaM0GZNECYNECYND+XND6W",
"ND2VNDyTNDuSNDqRNDmPNTiONTaNNTWMNTWLNjSKNjSKNzOKNzOKODOKODSLOTSLOTWMOjWMOjaNOTeNOTmNOTqNOTuNODyNNz2NNj+MNUCMNEGLM0OKMUSJMEaIL0eHLUmGLEqGKkyFKU6FKFCFJ1GFJlOFJVWF",
"JFeGI1mGIlqHIVyHIV2IIF6JH2CKH2GLHmGLHmKMHmOMHWONHWSNHWSOHGWOHGWPG2WPG2WPG2WQG2WQG2WQGmaQGmaQGmaQGmaPGWePGWePGWeOGWiOGGiOGGmNF2mNF2qMFmqMFmqMFmuLFWuLFWuLFWuKFWuK",
"FWiIFWiIFWeIFWaIFWSIFWOJFWGJFWCJFl6JFlyKFluKF1mKF1eLF1aMF1WMGFSNGFSNGVOOGVKOGVKPGVKPGVKPGVGQGlGQGlGQGlGQGlGQGlGQGlGQGlGQGlGQGlGQG1GRG1CRHFCRHVCSHlCSH0+TIE+TIE6T",
"IU2UIk2VJEyVJUuVJkuWJ0qWKEmWKUiWKkeWKkeWK0aWLEWWLEWWLUSWLUSWLUSWLkSWLkOWL0OWL0OXL0SXL0SXL0SXMESYMESYMESZMEWaMEWaMEWbMEWbMUWbMUWbMUWbMUWbMUWbMUSaMUOZMkKYMkGXMkCW",
"Mj+UMj6TMj2RMjuQMjqOMjmMMziLMzaKNDWJNDSINTSINTOHNjOINzOINzOIODOJOTOKOTSLOjWLOjWMOjaMOjeNOjmNOjqNOTuNODyNNz2MNz+MNkCLNEGLM0KKMkSJMEaIL0eILUmHLEuHK0yHKk6HKVCHJ1KH",
"JlSIJlaIJViJJFmKI1uLIlyLIV2MIV6NIGCNIGCOH2GPH2KPHmKQHmKQHmORHWORHWORHGORHGSRHGSSHGSSHGSSG2SSG2WRG2WRG2WRGmaRGmaRGmaQGWeQGWeQGWiPGGiPGGmOF2mOF2qOF2qNFmqNFmqNFmuN",
"FWiLFWiMFWeMFWaMFmWMFmOMFmKMFmCNF1+NF12OF1uOGFqPGFmPGVeQGVaQGVWQGlWRGlSRGlSRGlORGlKRGlKRGlKRGlKRGlGRGlGRGlGRGlGQGlGQGlGQGlGQGlGQG1GRG1GRG1GRHFGSHVCSHlCTH1CTH1CU",
"IE+VIU+WIk6WI06WJE2XJUyXJkyXJ0uYKEuYKUqYKkqYKkmYK0iYK0iYLEeYLEeYLEeYLEeYLUeZLUeZLUeZLUeaLUeaLUeaLUebLkibLkibLkicLkicLkicLkicLkicLkicLkecL0ebL0abL0aaL0WYL0SXL0OW",
"L0KUL0CSLz+RLz2PLzyNMDqLMDmKMDiIMTaHMTWGMjSGMzSGNDOFNDOGNTKGNjKHNzOIODOIODOKOTSLOjWLOjWMOjaMOjiNOjmNOTqNODuNODyNNz2MNj+MNUCMNEGLMkOLMUWKMEaKLkiJLUqJLEyJK06JKVCK",
"KFGKJ1OLJlWLJVeMJFiMI1qNIluOIVyPIV2QIF6QIF+RH2CRH2CSHmGSHmGSHmGTHWGTHWKTHGKTHGKTHGKTHGKTHGOTG2OTG2OTG2STG2STGmWSGmWSGmaSGWaSGWaRGWeRGGeRF2iQF2iQF2iQF2mQFmmQFmmP",
"FmiPFmeQFmaQFmaQFmWRFmORF2KRF2CRF1+SGF2SGVySGVuTGlmTGliTGleTG1aUG1WUG1SUG1SUG1OUHFKUHFKTG1GTG1GTG1GSG1GSG1GRGlGRGlCRGlCQGlCQGlCQGlCRGlCRG1CRG1GSHFGSHFCTHVCUHlCV",
"H1CWIFCXIVCXIk+YIk+YJE+ZJU6ZJU6aJk2aJ02bJ0ybKEybKUubKUubKkubKkqbKkqbK0qcK0qcK0qcK0qcK0qcK0qcK0qdK0udK0udK0udK0ueK0ueK0ueLEueLEueLEudLEqdLEqcLEmcLEmbLEiZLEaYLEWX",
"LESVLEOTLEGRLECPLD6NLDyLLTuJLTmILTiHLjaGLzWFMDSFMTSEMjOFMzOFNDKGNTKHNjKINzOJODOKODSLOTSMOjWNOjaNOjeOOjiOOjmPOTqPODuPNzyONj6ONT+ONEGNM0KNMUSNMEaNL0eMLUqMLEuNK02N",
"Kk+NKVGOJ1OOJlWPJVaQJFiRI1mRIluSIVySIVyTIF2TH16UH1+UHl+VHmCVHmCWHWCWHWCWHGCWHGCWHGGWHGGWHGGWG2GWG2KWG2KWG2KVGmOVGmOVGmSUGmSUGWWUGWWUGWaTGGaTF2eTF2eTF2eTF2iTF2iS",
"FmeSFmaSFmaSF2WTF2STF2KTGGGUGGCUGV+UGV2VGlyVGlqVG1mWG1iWHFeWHFaWHFWWHFSWHVOVHVKUHVGUHVGTHFCTHFCSHFCRG0+RG0+QG0+PGk+PGk+OGk+OGk+OGk+OGk+OGlCPGlCQG1CQG1CRHFCSHFCT",
"HVCUHlCVH1CWIFCXIVCYIlCZIlCZI1CaJE+bJU+bJU+bJk6cJ06cJ06cJ02cKE2cKE2cKE2dKU2dKU2dKU2dKU2dKU2dKU2dKU2dKU2eKU2eKU6eKU6eKU6eKU6eKU2eKU2dKU2dKUycKUycKUubKUqZKUmYKUiW",
"KUaUKUWTKUSRKUKPKUCNKj+LKj2JKjuHKzqGKziFLDeDLTWDLjWDLzSDMDODMTOEMzKFNDKGNTOHNjOINzOJODSLODSMOTWNOjaOOjeOOjiPOTmQOTqQODuQNzyQNj6QNT+QNEGPM0KPMUSPMEaPL0iPLUqPLEyP",
"K06QKVCQKFGRJ1ORJlWSJVaSJFiTIlmUIVqUIVuVIFyVH1yWH12WH12WHl6XHl6XHV6XHV+XHF+XHF+XHF+XHF+XHGCXG2CXG2CXG2CXG2GXGmGXGmKWGmKWGmOWGWOWGWSVGWSVGGWVGGWUF2WUF2aUF2aUF2aU",
"F2aUF2aUF2WVF2SVGGOVGWKWGWGWGWCXGl6XGl2XG1uXG1qXHFmXHFeXHVaXHlWXHlSWHlOWHlKVHlGUHlCTHk+SHk+RHU6QHE6PHE2OG02NG02MGk2LGk2LGk2KGU2KGU2LGU6LGU6LGU+MGk+NGk+OGlCQG1CR",
"HFCSHFCTHVGUHlGWH1GXIFGYIFGZIVGZIlGaIlGbI1GbJFGcJFCcJVCcJVCcJlCdJlCdJlCdJlCdJlCdJlCdJlCdJlCdJlCdJlCdJlCeJlCeJlCeJlCeJlCdJlCeJlCdJlCdJk+cJk+cJk+bJk6aJk2ZJkyYJkuW",
"JkmUJkiSJkaRJkWOJkOMJkGKJz+IJz6HJzyFKDqDKTmCKjiCKzaBLDWBLTWCLzSCMDSDMTOEMzOGNDOHNTOINjSJNzSLODWMODWOOTaOOTiQOTiQOTmRODuRODyRNz2SNj+SNUCSNEKRMkSRMUWRMEeRLkmSLEuS",
"K02SKk+SKVCTJ1KTJlSUJVWUJFeVIliVIVmWIVqWIFuXH1yXH1yXHl2XHl2YHV2YHV2YHF2YHF6YHF6YHF6YG16YG16YG1+YG1+YG1+YGmCXGmCXGmCXGmGXGmGXGWKXGWKWGWOWGGOWGGSWGGSWF2SWF2WWF2WW",
"F2WXGGWYGGSYGWOYGWKYGWGZGmCZGl+ZG16ZHFyZHFuZHVqZHliZHleZH1aYH1SYH1OXH1KWH1CVH0+UH06TH02RHk2QHkyOHUuNHEuLHEuKG0qJGkqIGkqHGUuHGUuHGUuHGEyHGEyIGE2JGU2KGU6LGU+NGlCO",
"GlCQG1GRG1GTHFGUHVKVHlKXH1KYH1KZIFKaIFKaIVKbIlKcIlKcIlKdI1KdI1KdI1KdJFKeJFKeJFKeJFKeJFKeJFKeJFKeJFKeJFKeJFKeJFKeJFKeI1KeI1KeI1KdI1KdI1KdI1GcI1GbI1CaI1CZI06YI02X",
"I0yVI0uTI0mRI0iPI0aNJESLJEKJJEGHJT+GJT2EJjyDJzqCKDmBKjiBKzeBLDaCLTWDLzWEMDWFMjWHMzWINTWKNjWLNzaNNzaOODePODiRODmSODqTODuTODyUNz2UNj+UNUGUNEKUMkSUMUaUMEeULkmVLUuV",
"K02VKk+VKVCWJ1KWJlOXJVWXJFaXIliYIViYIFqYIFuZH1uZHlyZHlyZHVyZHVyZHF2ZHF2ZHF2ZG12ZG12ZG12ZG12ZG16ZG16ZGl6ZGl6ZGl+YGl+YGmCYGWCYGWGYGWGYGWKYGGKYGGKYGGOYGGOYF2OYF2OY",
"GWOZGWOZGWKZGmKZGmGaGmCaG16aG12aHFyaHVuaHlmaHliaH1aZH1WZIFOYIFKXIFCWIE+VIE6TIE2SIEuQIEqOH0mMHkiKHkiJHEeHHEeFG0eEGkeDGUeCGUeCGEeBF0iBF0iCF0mDF0qEF0uFF0yGF0yIGE2K",
"GU6LGU+NGlCPG1GRG1GSHFKUHVKVHVKWHlOYH1OZH1OZIFOaIFObIFObIVOcIVOcIVOcIVOdIVOdIVOdIVOdIVOdIVOdIVOdIVOdIVOdIVOdIVOdIVOdIVOcIVOcIVOcIVOcIVObIVKaIVKaIVGZIVGYIVCXIU+W",
"IU6UIU2TIUuRIUqPIUiNIUeLIUWJIUOHIkGGI0CEIz6DJDyCJTuBJjqBKDmBKTiBKzeCLDaDLjaELzaGMTaHMjaJNDaLNTeNNjeONziPNzmRNzqSODuTNzyUNz2VNz6VNkCWNUGWNEKWMkSXMUaXMEeXLkmXLUuX",
"K02XKk6YKFCYJ1KYJlOYJFWYI1aZIleZIViZIFiZH1qZH1qZHluZHVuZHFuZHFuZHFuZG1uZG1yZG1yZG1yZGlyZGlyYGlyYGlyYGl2YGl2YGl2YGV2YGV6YGV6YGV+YGV+YGV+YGGCYGGCYGGGYGGGYF2GYF2GY",
"GWKaGmGaGmGaGmCaG1+aG16aHF2aHVuaHlqaHliaH1eaIFWZIFSZIVKYIVGXIU+VIU6UIUySIUuRIUmOIUiMIEeKH0aIH0WGHkSEHEOCG0OAG0J+GkJ9GUJ8GEN7F0N7F0R7FkR7FkV8FkZ+Fkd/FkiAFkmCF0uE",
"F0yGF02JGE6KGU+MGlCPGlGQG1GSG1KTHFKUHFOWHVOXHVOYHlOYHlOZH1OZH1SaH1SaH1SaH1SbH1SbH1SbH1SbH1SbH1SbH1SbH1SbH1SaH1SaH1SaH1SaH1SaH1SaH1OaH1OZH1OZH1OZH1KYH1KXH1GWH1CV",
"H1CUH06SH02RH0yPH0qNH0mLH0eJH0WIIESGIEKEIUCDIj+CIz2BJDyBJTuBJzqBKDmCKjiCKziELTeFLjeHMDeIMTiKMziMNDmONTmQNjqRNjuTNjyUNj2VNj6WNj+XNUGYNEKYM0OYMkWYMUaZL0iZLUqZLEuZ",
"K02ZKU+ZJ1CZJlKZJVOZJFSZIlWZIVaZIFeZH1iZH1iZHlmZHVmZHFqZHFqYG1qYG1qYG1qYGlqYGlqYGlqXGlqXGlqXGlqXGVuXGVuXGVuXGVuXGVyXGVyXGVyXGV2XGF2XGF2XGF6XGF6XGF6XGF6XF1+XF1+X",
"Gl+bGl+bG16bG12cHFycHFucHVqbHlmbH1ebIFabIFSaIVOZIVGZIk+XIk6VIkyUIkqSIkmQIkeOIkaLIUSJIEOGIEKEH0GBHj9/HD98Gz57Gj55GT53GD52Fz51Fj51Fj91FUB2FUF2FUJ4FUN5FUR7FUZ9FUd/",
"FkiCFkqEF0uGF0yJGE2LGE+NGVCOGlCQGlGSG1KTG1KUG1KVHFOWHFOXHFOYHVOZHVSZHVSZHVSZHVSZHVSZHVSZHVSZHVSZHVSZHVSZHVSZHVSZHVSZHFSZHFSZHFOYHFOYHFOYHFOYHFOXHFOXHFKWHFKWHFGV",
"HFCUHFCTHE+RHE2QHUyOHUuNHUmLHUeJHkaIHkSGH0OFIEGEIUCDIT6CIz2CJDyCJjuDJzuDKTqFKjqGLDqILTqJLzqLMDqNMTqPMzuRNDyTNDyUNT2VNT6XNUCYNEGZNEKaM0OaMkWaMUabL0ebLkmbLEubK0yb",
"Kk2bKE+bJ1GbJVKbJFObIlSaIVWaIFaaH1aaHleaHleZHViZHFiZG1iZG1iYGliYGliXGliXGliXGViWGViWGViWGViWGViWGViWGViWGVmWGVmWGFmWGFqWGFqWGFqWGFuWGFuWGFuXGFyXF1yXF1yXF1yXF1yX",
"G12bG1ybHFybHFubHVqbHlmbHlibH1abIFWaIVOZIVKZIlCXIk6WI0yVI0qTJEiRJEePI0WMIkOJIkKHIUCEID6BID1+Hzx7HTt4HDp2GzpzGjlxGDlwFzlvFjluFTpuFTpuFDtuFDxvFD1xFD9yFEB0FEJ2FEN5",
"FEV7FUZ+FUiAFkmDFkuFF0yIF02KGE6LGE+NGVCPGVGQGlGSGlKTGlKUGlKUG1OVG1OVG1OWG1OWG1OWG1OWG1OWG1OWG1OWG1OWG1OWG1OVG1OVG1OVG1OVG1OVG1OVG1OVG1OVG1OVG1KVG1KUG1KUG1KUG1GT",
"G1GSG1CSG0+QG0+PG02OG0yNG0uLG0mKHEiIHEeHHUWGHkSFH0KEIEGDIUCDIj+DIz6DJT2EJjyFKDyGKTyIKzyJLDyLLjyNLzyPMD2RMT2TMj6VMj+WMkCYMkGZMkKaMkSbMUWbMEabL0icLkmcLEucK0ycKk2c",
"KE+cJ1CbJVGbJFKbIlObIVSaIFWaH1WaHlaZHVaZHFaYHFaXG1aXGlaWGlaWGlaVGVaVGVaUGVaUGVaUGFaTGFaTGFaTGFaTGFaTF1aTF1aTF1aTF1eTF1eUF1eUF1iUF1iUF1iUF1mUF1mUF1mVF1mVF1mVF1qV",
"HFubHFqbHFmbHVibHleaH1aaH1WaIFOZIVKYIlCXIk6WI0yVJEuTJEmRJEePJEWNJEOKJEGHIz+EIj2BITx+IDp7Hzh3Hjd1HDZxGzVvGjVsGTRqFzRpFjRnFTRmFDVmFDVmEzZnEzhoEzlpEjprEzxtEz1vEz9y",
"E0F0FEJ3FER6FEZ8FUd/FUmBFkqEFkuGF0yIF02KF06MGE+NGFCOGVCPGVGQGVGRGVGRGVKSGVKSGVKSGVKSGVKSGVKSGVKSGVKSGVKSGVKRGVGRGVGRGVGRGVGRGVGRGVGRGVGRGVGRGVGRGVGRGVGRGVGRGVGR",
"GVGQGVCQGVCPGU+OGk6OGk2NGkyLGkuKGkqJG0mIG0iHHEaGHUWFHkSFH0OEIEGEIUGFIkCFJD+GJT+HJz6JKD6KKj6MKz6OLD+QLkCSL0CTL0GVMEKXMEOYMESZMEWbMEabL0ecLkidLUmdLEudK0ydKk2dKE+d",
"J1CcJVCcJFGbIlKbIVOaIFOaH1SZHlWYHVWYHFWXG1WWG1WVGlWUGlSUGVSTGVSSGFSRGFORF1OQF1OQF1OQF1OPF1OPF1OPF1OPF1OPF1OPF1OPF1SQF1SQF1SQF1WQF1WRF1WRF1aRF1aSF1aSF1aSF1aSF1eT",
"HVmbHlibH1eaH1eaIFWaIVSZIVOZIlGYI1CXI06VJEyUJUqTJUiRJUaOJkSMJUKJJT+GJT6DJDyAIzp8Ijh5ITZ1IDVyHjNvHTJsGzJpGjFmGDBkFzBiFjBhFTBgFDFfFDFfEzJgEjRhEjVjEjZlEjhnEjppEjts",
"Ez1uEz9xFEF0FEN3FUR5FUZ8Fkd/FkmBFkqDF0uFF0yHF02JGE6KGE+LGE+MGFCNGFCNGFCOGFCOGFGOGFGOGFGOGFGOGFCOGFCOGFCOGFCOGFCNGFCNGFCNGFCNGFCNGFCNGFCOGFCOGFGOGFGOGFGOGFGOGFGP",
"GVGPGVGPGVCOGVCOGVCOGk+NGk6MGk2LGk2LG0yKG0uJG0mIHEiIHUeHHkaHH0WHIESHIUSII0OIJEOJJkKKJ0KMKEKOKkKQK0ORLEOTLUSVLkSXLkWYL0aaL0ebL0icLkmdLkqeLUueLEyeK02eKk6eKFCeJ1Ge",
"JlGdJFKcI1OcIlObIVOaIFSZH1SYHVSXHVSWHFSVG1SUGlOTGlOSGVORGVOQGFKPGFKOGFGNF1GNF1GMF1GMF1GMF1GLF1GLF1GLF1GLF1GLF1GMF1GMF1KMF1KNF1KNF1KNF1OOF1OOF1OOGFOPGFSPGFSQGFSQ",
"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",
"H0aJIEWIIESIIUOHIUKGIkCFIj+DIz2CIzuAIzl9JDd7JDV4IzN1IzFyIi5uIixrISpnIChjHiZfHSVbHCNXGiFTGSBQFx9MFh5JFR1HExxEEhxCERtBEBs/Dxs+Dxw+Dhw+DR0/DR4/DR9BDSBCDSFEDSNGDSRJ",
"DSZLDihODipRDytTDy1WDy9ZEDFbEDJeEDRgETVjETZlEThnETloETppEjprEjtsEjxsEjxtEjxtEjxtEjxuEjxtEjxtEjxtEjxtEjxtEjxsEjtsEjtsEjtsEjtsEjxtEjxtEjxuEj1uEj5vEj5xEj9yE0BzE0J1",
"FEN3FER5FEV7FEZ9FUd+FUiAFUmCFUuEFkyFFkyGFk2IF02JF06KF06LGE6MGU6NGk6NGk+PG0+QHE+QHE+RHU+SHk+UH0+VIFCWIFCXIVCYIVGaIlGaIlGbIlKcIlKcIlKcIVKcIVKcIFKbIFKaH1KYHlKXHVGV",
"HFGUG1CSG0+PGk6NGU2KGEyIF0qFFkiCFkeAFUZ9FUR7FEN4FEJ2FEB0Ez9yEj5xEj1vEjxuEjxtEjtsEjtrEjpqETpqETpqEjpqEjpqEjpqEjtrEjtrEjtsEjtsEjxtEzxuEzxuFDxvFD1wFD1wFD1xFD1xFT1y",
"H0KDH0GDIECCID+CIT6AIT1/Ijt+Ijl8Ijd6IjV3IzN1IjFyIi9vIi1sIStoIClkHydhHiVdHSNZGyJVGiBSGB5OFx1KFhxIFBtFExtCEhpAEBk+EBk8Dxk7Dhk6DRk6DRo6DBo6DBs7DBw8DB0+DB4/DCBBDCFE",
"DSNGDSRIDSZLDShNDilQDytSDy1VDy5YDzBaEDFcEDJeEDNgEDRhEDVjETZkETdlETdlETdmEThmEThnEThnEThnEThmEThmETdmETdmETdmETdlETdlETdlETdlETdmEThmEThnETloETlpETpqEjtsEjxtEj5v",
"Ej9xEkBzE0J1FEN4FEV6FEZ8FEd+FUmAFUqDFUuFFkyGFk2IFk6JF06LF0+MGE+NGFCOGVGQGlGRG1GSG1GTHFGUHFGVHVKWHlKXH1KYH1KZIFOaIFObIFObIFOcIFScIFSbH1SbH1SaHlOZHVOYHVKWHFKVG1GT",
"G1CQGk6OGU2LGEyJF0qGFkmDFkeAFUZ9FUR6FEJ4FEF1Ez9yEj5wEjxuEjtsETpqETloEThnETdmETdlETZkETZkEDZjEDVjETVjETVjETZkETZkETZlETZlETdmETdmEjdnEjhoEjhoEjhpEzhqEzlqFDlqFDlr",
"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",
"FyNQFyJQFyJPFyFPFyFOFyBNFx9MFx5KFh1JFhxHFhtFFRpEFRlCFBhAExc+Ehc8EhY6ERU4EBQ2DxM0DhMyDhIxDRIwDBIvDBEtDBEsCxEsCxErCxErChArChAqChAqChEqChEqChErChErChErChErChIsChIs",
"ChMtChMuChMvCxQwCxUwCxUxCxYyCxczCxc0Cxg1Cxg2Cxg2Cxk3DBk3DBo4DBo4DBo5DBo5DBo5DBo5DBo5DBo5DBo5DBo5DBo5DBo5DBo5DBo4DBo4DBo5DBo5DBo5DBs5DBs6DBw6DBw8DB09DB0+DB4/DR9B",
"DSFDDSJFDSRIDiZKDihNDilQDytTEC5XEDBaETJeETVhETdlEjloEjtsEz5vE0ByFEJ2FER4FUV7FUd9FUh/FkmBFkqDFkuEFkuFFkuFFkuFFkuFFkuFFkqEFkqCFkmBFkd/FUZ8FUR6FUN3FEF1Ez9xEzxuEjpq",
"EjhnETVjETNfEDFcEC9YECxVDypRDihODiZLDiRIDSNGDSFDDSBBDB4/DB0+DB08DBw7DBs6DBo5DBo5DBo4DBk4DBk4DBk3DBk3DBk3DBk4DBk4DBo4DBo4DBo5DBo5DBo5DBo6DRs6DRs7DRs7DRs7DRs8DRs8",
"FR9KFR9JFR5JFR5IFR1HFR1GFRxFFBtEFBpDFBlBExlAExg+Ehc9EhY7ERY5ERU3EBQ2DxM0DhMzDhIxDRIwDRIvDBEuDBEtCxEsCxErCxArCxAqChAqChAqChAqChAqChAqChAqChAqChAqChEqChErChErChEr",
"ChIsChIsChItChMtChMuChQvCxQwCxQwCxUxCxUyCxYyCxYzCxczCxc0Cxc0Cxc1Cxg1Cxg1Cxg1Cxg1Cxg1Cxg1Cxg1Cxg1Cxg1Cxg1Cxc1Cxc1Cxc1Cxc1Cxc1Cxg1Cxg1Cxg2Cxg2Cxk3DBo4DBo5DBs6DBw8",
"DB0+DR9ADSBCDSJEDSRHDiZKDihNDipQDyxUEC5XEDBaETJeETVhEjdlEjloEjtsEz1vEz9yE0F0FEJ3FER5FUV7FUZ8FUd+FUd+FUd/FUd/FUd/FUd+FUZ9FUZ8FUV6FUN4FEJ2E0BzEz5wEzxtEjpqEjhnETVj",
"ETNfEDFcEC9YECxVDypRDihODiZLDiRIDSJFDSFCDR9ADB4+DB08DBw6DBo5DBo4Cxk3Cxg2Cxg1Cxc1Cxc0Cxc0Cxc0Cxc0Cxc0Cxc0Cxc0Cxc0Cxc0Cxc1Cxc1DBc1DBg1DBg2DBg2DBg2DBg3DBg3DBg3DBg3",
"ExxEExxEExtDExtDExpCExpCExlBEhlAEhg+Ehc9Ehc8ERY6ERU5EBQ4EBQ2DxM1DhM0DhIyDRIxDRIwDBEvDBEuCxEtCxEsCxAsCxArChArChArChArChAqChAqChAqChAqChAqChAqChAqChArChArChErChEr",
"ChEsChEsChEsChItChItChIuChMuChMvChMvCxQwCxQxCxQxCxUxCxUyCxUyCxUyCxUyCxUzCxYzCxYzCxYzCxYzCxYzCxUzCxUzCxUyCxUyCxUyCxUyCxUyCxUyCxUzCxYzCxYzCxY0Cxc1Cxc1Cxg2Cxg3DBk5",
"DBo6DBw8DB0+DB5ADSBDDSJFDSRIDiZLDihODypRDyxVEC5YEDBbETJfETViETdmEjlpEjtsEzxuEz5xEz9zE0F1FEF2FEJ3FEN4FEN5FEN5FEN5FEJ4FEJ3FEF2E0B0Ez9yEz1wEjttEjlqEjdnETVkETNgEDFd",
"EC9ZECxWDypTDihPDiZMDiRJDSJGDSFDDR9BDB0/DBw8DBs7DBo5Cxg3Cxg2Cxc1Cxc0CxYzCxYzCxUyCxUyCxUyCxUyCxUyCxUyCxUyCxUyCxUyCxUyCxUyCxUyCxUzCxUzCxUzCxYzDBY0DBY0DBY0DBY0DBY1",
"ERk/ERk+ERg+ERg9ERg9ERc8ERc7ERc7ERY6EBU5EBU4DxQ3DxQ2DhM0DhMzDRIyDRIxDRIwDBEvDBEuDBEtCxEtCxAsCxAsChArChArChArChAqChAqChAqChAqChAqChAqChAqChAqChAqChAqChAqChArChAr",
"ChErChErChErChEsChEsChEsChItChItChItChIuChMuChMvChMvChMvChMvChMwChQwCxQwCxQwCxQwCxQwCxQwCxQwCxQwCxQwChQwChMwChMwChMwChMwChMwCxQwCxQwCxQxCxQxCxUxCxUyCxYzCxY0Cxc1",
"Cxg2Cxk4DBo6DBw8DB0+DB5ADSBDDSJFDSRIDiZLDihODypRDyxVEC5YEDBbETJfETRiETZlEjhnEjlqEjtsEjxuEz1vEz5wEz5xEz5yEz5yEz5xEz5xEz1wEzxuEjtsEjprEjhoETdmETVjETNgEDFcEC9ZECxW",
"DypTDihPDiZMDiRJDSJGDSFDDR9BDB0+DBw8DBo6Cxk4Cxg3Cxc1Cxc0CxYzCxUyCxQxCxQxCxQwChMwChMvChMvChMvChMvChMvChMvChMvCxMvCxMvCxMwCxMwCxMwCxQwCxQxCxQxCxQxCxQxCxQxCxQxCxQy",
"EBc6EBc5EBY5EBY5EBY4DxU4DxU3DxU3DxQ2DhQ1DhM0DhMzDhMyDRIxDRIxDRIwDBEvDBEuDBEtCxEtCxAsCxAsCxArChArChArChAqChAqChAqChAqChAqChAqChAqChAqChAqChAqChAqChAqChAqChAqChAq",
"ChAqChArChArChErChErChErChEsChEsChEsChEsChItChItChItChItChItChIuChIuChIuChIuChIuChIuChIuChIuChIuChIuChIuChIuChIuChIuChIuChIuChIuChIuChMuChMvChMvChMwCxQwCxQxCxUy",
"CxYzCxc1Cxg2Cxk4DBo6DBw8DB0+DB5ADSBDDSJGDSRIDiZLDihODypRDyxVEC5XEC9bEDFdETNgETRiETZkETdmEjhoEjlpEjlqEjlqEjpqEjlqEjlpEjhoEjdnETZlETVjETNgETJeEDBbEC5YECxWDypSDihP",
"DiZMDiRJDSJHDSFEDR9BDB0+DBw8DBo6Cxk4Cxg2Cxc1CxYzCxUyCxQxCxQwChMwChMvChMuChIuChIuChItChItChItChItChItChItChItChItChItChIuChIuChIuChIuCxIuCxIuCxIvCxMvCxMvCxMvCxMv",
"DhU3DhU3DhQ2DhQ2DhQ2DhQ1DhM1DhM0DRM0DRMzDRIyDRIyDRIxDBIwDBEwDBEvCxEuCxEuCxAtCxAtCxAsChAsChAsChAsChArChArChArChArChArChArChArChArChArChArChArChArChArChArChArChAr",
"ChArChArChArChArChAsChAsChAsChEsChEsChEsChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChIuChIuChIuChIvChMvChMwChMx",
"CxQyCxUzCxY0Cxc1Cxg3Cxk5DBo7DBw9DB0/DB5BDSBEDSJHDSRJDiZMDihPDilSDytVECxXEC5aEDBcEDFeETJgETNhETRiETRjETRjETRjETRjETRiETNhETJgEDFeEDBcEC9aEC1YDytVDypSDihQDiZNDiRK",
"DSNIDSFFDR9CDB1ADBw9DBo7Cxk5Cxg3Cxc2CxY0CxUzCxQyChMxChMwChMvChIvChIuChIuChItChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEtChEuChEuChEuChIuChIuCxIuCxIu",
"DRQzDRQzDRQzDRQzDRMzDRMyDRMyDRMyDBMxDBMxDBIwDBIwDBIvDBIuCxIuCxItCxEtCxEtCxEsChEsChEsChEsChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChEr",
"ChErChErChErChErChErChErChErChErChEsChEsChEsChEsChEsChEsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChIsChItChItChItChIuChMuChMv",
"ChMvChQwCxUyCxUzCxY0Cxc1Cxk3Cxo5DBs7DBw9DB4/DR9BDSFEDSNGDSRJDiZLDidODilQDypSDyxVDy1XEC5YEC9ZEDBaEDBbEDBcEDBcEDBbEDBbEC9aEC5YEC1XDyxVDytTDilRDihPDiZMDSVKDSNHDSFF",
"DSBCDB5ADB0+DBs8DBo5Cxk4Cxg2Cxc0CxYzCxUyChQxChQwChMvChMuChIuChItChItChItChIsChIsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChIsChIsChIsChIsChItChItChItChItChItChIt",
"DBMxDBMxDBMxDBMwDBMwDBMwDBIwDBIvDBIvDBIvCxIuCxIuCxItCxItCxEtCxEtChEsChEsChEsChEsChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChEr",
"ChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChErChEsChEsChEsChEsChEsChEsChEsChEsChEsChErChErChErChErChErChErChEsChEsChEsChEsChIsChIsChItChItChIt",
"ChMuChMuChQvChQwCxUyCxYzCxc0Cxg2Cxk3Cxo5DBs7DB09DB4/DB9BDSFDDSJGDSRIDSVKDiZMDidODilQDipRDipSDytTDytUDyxUDyxUDytUDytTDytSDipRDilQDihODidMDiVLDSRIDSNGDSFEDSBCDB5A",
"DB0+DBw8DBo6Cxk4Cxg2Cxc0CxYzCxUyChQxChQwChMvChMuChItChItChItChIsChIsChEsChEsChEsChErChErChErChErChErChErChErChErChErChErChEsChEsChEsChEsChEsChEsChEsChEsChEsChEs",
"CxIwCxIwCxIvCxIvCxIvCxIvCxIvCxIvCxIuCxIuCxEuCxEuCxEtChEtChEtChEtChEtChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEs",
"ChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEtChEtChItChIt",
"ChIuChIuChMvChMwChQwChQxCxUzCxY0Cxc1Cxg3Cxk4Cxo6DBs8DB0+DB5ADB9BDSBDDSFFDSNHDSRIDSRKDiVLDiZMDiZNDidODidODidODidODidNDiZNDiZMDSVKDSRJDSNHDSJGDSBEDB9CDB5ADB0+DBs8",
"DBo6Cxk5Cxg3Cxc1CxY0CxUzChQyChQxChMwChMvChIuChIuChItChItChEtChEtChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEsChEs",
"DBIuDBIuDBIuDBIuDBIuCxEuCxEuCxEuCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEs",
"CxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEtCxEt",
"CxItCxItCxIuCxIuCxMvCxMwCxQwCxQyCxUzDBY0DBc1DBg3DBk4DBo6DBs7DRw9DR0+DR5ADR9CDSBDDSFEDSFFDiJGDiJHDiNHDiNIDiNIDiNHDiNHDiJGDiJGDSFEDSBDDR9CDR5ADR0/DRw9DBs8DBo6DBk4",
"DBg3DBc1DBY0CxUzCxUyCxQxCxMwCxMvCxMuCxIuCxIuCxItCxEtCxEtCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEs",
"CxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEs",
"CxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEs",
"CxEtCxEtCxItCxItCxIuCxIuCxMvCxMwCxQxCxQyDBUzDBY0DBc1DBg2DBg4DBk5DRo6DRs7DRw9DR0+DR0/DR5ADR5BDR9BDR9CDR9CDR9CDR9CDR9CDR5BDR5ADR4/DR0+DRw9DRs8DRo7DBk5DBk4DBg3DBc1",
"DBY0DBUzCxUyCxQxCxMwCxMvCxMvCxIuCxIuCxItCxEtCxEtCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEsCxEs",
"CxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEt",
"CxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEt",
"CxEtCxEtCxEuCxEuCxIuCxIuCxIvCxIvCxMwCxMxCxQyCxQzDBU0DBY0DBY1DBc2DBg4DBk5DBk6DBo7DRo8DRs8DRs9DRw9DRw+DRw+DRw+DRw+DRw9DRs9DRs8DRo8DBo7DBk6DBk5DBg4DBc3DBc2DBY1DBU0",
"CxQzCxQyCxMxCxMwCxMwCxIvCxIvCxIuCxEuCxEuCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEt",
"CxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEt",
"CxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEt",
"CxEtCxEtCxEtCxEtCxEuCxIuCxIuCxIvCxIvCxMvCxMwCxQxCxQxCxUyDBUzDBY0DBY1DBc2DBc2DBg3DBg4DBk5DBk5DBk5DBk6DBk6DBk6DBk6DBk6DBk5DBk5DBg4DBg3DBg3DBc2DBY1DBY0DBUzCxUyCxQy",
"CxQxCxMwCxMwCxMvCxIvCxIuCxIuCxEuCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEtCxEt",
"CxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxIt",
"CxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxIt",
"CxItCxItCxItCxItCxItCxItCxIuCxIuCxMuCxMvCxMvCxMvCxQwCxQwCxQxCxUyCxUyDBYzDBY0DBY0DBc1DBc1DBg2DBg2DBg2DBg2DBg2DBg2DBg2DBg2DBc1DBc1DBc0DBY0DBYzCxUzCxUyCxUxCxQxCxQw",
"CxQwCxMvCxMvCxMuCxMuCxIuCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxItCxIt",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIu",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIu",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIvCxIvCxMvCxMvCxMwCxMwCxQxCxQxCxQxCxQyCxUzCxUzCxUzCxU0DBY0DBY0DBY1DBY1DBY1DBY1DBY0DBY0CxY0CxUzCxUzCxUzCxUyCxQyCxQxCxQxCxMwCxMw",
"CxMwCxMvCxMvCxIvCxIvCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIu",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIu",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIu",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIvCxIvCxMvCxMvCxMwCxMwCxMwCxQxCxQxCxQxCxQxCxQyCxQyCxUyCxUyCxUyCxUyCxUyCxUyCxQyCxQyCxQxCxQxCxQxCxQxCxMwCxMwCxMwCxMvCxMv",
"CxIvCxIvCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIu",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIu",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIu",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIvCxIvCxIvCxMvCxMvCxMvCxMwCxMwCxMwCxMwCxMwCxQxCxQxCxQxCxQxCxQxCxQxCxQwCxMwCxMwCxMwCxMwCxMwCxMvCxMvCxMvCxIvCxIv",
"CxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIuCxIu",
"CxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIv",
"CxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIv",
"CxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIwCxIwCxIwCxIwCxMwCxMwCxMwCxMwCxMwCxMwCxMxCxMxCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxIwCxIwCxIwCxIvCxIvCxIv",
"CxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIv",
"CxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIv",
"CxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIv",
"CxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIwCxIwCxIwCxIwCxIwCxIwCxIwCxIwCxIwCxIwCxIwCxIwCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIv",
"CxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIvCxIv",
"CxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMv",
"CxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMv",
"CxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMv",
"CxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMvCxMv",
"CxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMw",
"CxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMw",
"CxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMw",
"CxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMwCxMw",
"DBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMw",
"DBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMw",
"DBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMw",
"DBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMw",
"DBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMw",
"DBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMw",
"DBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMw",
"DBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMwDBMw",
"DBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMx",
"DBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMx",
"DBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMx",
"DBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMx",
"DBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMx",
"DBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMx",
"DBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMx",
"DBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMxDBMx",
"DBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQx",
"DBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQx",
"DBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQx",
"DBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQxDBQx",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQyDBQy",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
"DBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQzDBQz",
NULL };


static const char *const mg_bg_b64[] = {
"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",
"nvzS8OT/B+omEXx9m0aAAAAAAElFTkSuQmCC",
NULL };
static const char *const mg_icons_b64[] = {
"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",
NULL };
static const char *hr_png_decode(const uint8_t *f, size_t fn, uint32_t **pix, int *pw, int *ph);
static uint32_t g_hr_main[HR_W * HR_H];   /* v0.3: fondo del menu principal (imagen propia embebida) */
static uint32_t *g_mg_ic;                 /* v0.3: iconos 480x80 (6 de 80x80) */
static int g_mg_ic_ok, g_mg_bg_ok;
static int hr_b64v(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static size_t hr_b64_len(const char *const *lines)
{
    size_t n = 0;
    int i;
    for (i = 0; lines[i]; i++) n += strlen(lines[i]);
    return n * 3 / 4 + 8;
}

static size_t hr_b64_decode(const char *const *lines, uint8_t *out, size_t cap)
{
    size_t n = 0;
    uint32_t acc = 0;
    int bits = 0, i;
    const char *s;
    for (i = 0; lines[i]; i++)
        for (s = lines[i]; *s; s++) {
            int v = hr_b64v((unsigned char)*s);
            if (v < 0) continue;                       /* '=' u otro caracter: no aporta bits */
            acc = (acc << 6) | (uint32_t)v;
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                if (n < cap) out[n++] = (uint8_t)(acc >> bits);
                acc &= (1u << bits) - 1u;
            }
        }
    return n;
}

static uint32_t hr_rd16(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
static uint32_t hr_rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

/* 1 = fuentes listas. Todo se valida contra el tamano del bloque: si algo no cuadra, los menus usan el dibujo viejo. */
static int hr_load_faces(void)
{
    size_t cap = hr_b64_len(hr_faces_b64), n, pos = 0;
    int f, i;
    uint8_t *b = (uint8_t *)malloc(cap);
    if (!b) return 0;
    n = hr_b64_decode(hr_faces_b64, b, cap);
    g_hf_blob = b;
    if (n < 1 || b[0] != HF_COUNT) return 0;
    pos = 1;
    for (f = 0; f < HF_COUNT; f++) {
        uint32_t ng, dl;
        HrFace *fc = &g_hf[f];
        if (pos + 8 > n) return 0;
        fc->mid = (int8_t)b[pos]; fc->asc = b[pos + 1];
        ng = hr_rd16(b + pos + 2); dl = hr_rd32(b + pos + 4);
        pos += 8;
        if (pos + (size_t)ng * 11 + dl > n) return 0;
        fc->n = (int)ng;
        fc->g = (HrGlyph *)malloc(sizeof(HrGlyph) * (ng ? ng : 1));
        if (!fc->g) return 0;
        for (i = 0; i < (int)ng; i++) {
            const uint8_t *p = b + pos + (size_t)i * 11;
            fc->g[i].cp = (uint16_t)hr_rd16(p); fc->g[i].adv = p[2]; fc->g[i].xo = (int8_t)p[3]; fc->g[i].yo = (int8_t)p[4];
            fc->g[i].w = p[5]; fc->g[i].h = p[6]; fc->g[i].off = hr_rd32(p + 7);
            if ((size_t)fc->g[i].off + ((size_t)fc->g[i].w * fc->g[i].h + 1) / 2 > dl) return 0;
        }
        pos += (size_t)ng * 11;
        fc->bm = b + pos; fc->bmlen = dl;
        pos += dl;
    }
    return 1;
}

/* ---- primitivas ---- */
static void hr_rect(int x, int y, int w, int h, uint32_t c)
{
    int xx, yy;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > HR_W) w = HR_W - x;
    if (y + h > HR_H) h = HR_H - y;
    if (w <= 0 || h <= 0) return;
    for (yy = y; yy < y + h; yy++) {
        uint32_t *d = &g_hr[yy * HR_W + x];
        for (xx = 0; xx < w; xx++) d[xx] = c;
    }
}

static uint32_t hr_mix(uint32_t dv, uint32_t c, int a)      /* a = 0..255 (cuanto de c) */
{
    uint32_t r, g, b, t;
    t = ((c >> 16) & 255) * (uint32_t)a + ((dv >> 16) & 255) * (uint32_t)(255 - a) + 128; r = (t + (t >> 8)) >> 8;
    t = ((c >> 8) & 255) * (uint32_t)a + ((dv >> 8) & 255) * (uint32_t)(255 - a) + 128;   g = (t + (t >> 8)) >> 8;
    t = (c & 255) * (uint32_t)a + (dv & 255) * (uint32_t)(255 - a) + 128;                 b = (t + (t >> 8)) >> 8;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void hr_rect_a(int x, int y, int w, int h, uint32_t c, int a)
{
    int xx, yy;
    if (a <= 0) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > HR_W) w = HR_W - x;
    if (y + h > HR_H) h = HR_H - y;
    if (w <= 0 || h <= 0) return;
    for (yy = y; yy < y + h; yy++) {
        uint32_t *d = &g_hr[yy * HR_W + x];
        for (xx = 0; xx < w; xx++) d[xx] = hr_mix(d[xx], c, a);
    }
}

static void hr_px(int x, int y, uint32_t c)
{
    if (x >= 0 && x < HR_W && y >= 0 && y < HR_H) g_hr[y * HR_W + x] = c;
}

static void hr_line(int x0, int y0, int x1, int y1, int lw, uint32_t c)
{
    int dx, sx, dy, sy, err, e2, h = lw / 2;
    if (y0 == y1) { hr_rect(x0 < x1 ? x0 : x1, y0 - h, (x0 < x1 ? x1 - x0 : x0 - x1) + 1, lw, c); return; }
    if (x0 == x1) { hr_rect(x0 - h, y0 < y1 ? y0 : y1, lw, (y0 < y1 ? y1 - y0 : y0 - y1) + 1, c); return; }
    dx = x1 > x0 ? x1 - x0 : x0 - x1; sx = x0 < x1 ? 1 : -1;
    dy = y1 > y0 ? y0 - y1 : y1 - y0; sy = y0 < y1 ? 1 : -1;
    err = dx + dy;
    for (;;) {
        hr_rect(x0 - h, y0 - h, lw, lw, c);
        if (x0 == x1 && y0 == y1) break;
        e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static uint32_t hr_isqrt(uint32_t v)
{
    uint32_t r = 0, b = 1u << 30;
    while (b > v) b >>= 2;
    while (b) {
        if (v >= r + b) { v -= r + b; r = (r >> 1) + b; } else r >>= 1;
        b >>= 2;
    }
    return r;
}

/* disco y anillo con borde suave: la distancia al centro se mide en 1/256 de pixel */
static void hr_blend_px(int x, int y, uint32_t c, int a)
{
    if (a <= 0 || x < 0 || x >= HR_W || y < 0 || y >= HR_H) return;
    if (a >= 255) g_hr[y * HR_W + x] = c; else g_hr[y * HR_W + x] = hr_mix(g_hr[y * HR_W + x], c, a);
}

static void hr_disc(int cx, int cy, int r, uint32_t c)
{
    int x, y;
    for (y = cy - r - 1; y <= cy + r + 1; y++)
        for (x = cx - r - 1; x <= cx + r + 1; x++) {
            int d = (int)hr_isqrt((uint32_t)((x - cx) * (x - cx) + (y - cy) * (y - cy)) * 65536u), a = (r * 256 + 128 - d);
            if (a >= 256) a = 255;
            hr_blend_px(x, y, c, a);
        }
}

static void hr_ring(int cx, int cy, int r, int lw, uint32_t c)
{
    int x, y, ri = r - lw;
    for (y = cy - r - 1; y <= cy + r + 1; y++)
        for (x = cx - r - 1; x <= cx + r + 1; x++) {
            int d = (int)hr_isqrt((uint32_t)((x - cx) * (x - cx) + (y - cy) * (y - cy)) * 65536u);
            int ao = r * 256 + 128 - d, ai = d - (ri * 256 - 128), a;
            if (ao > 256) ao = 256;
            if (ai > 256) ai = 256;
            if (ao <= 0 || ai <= 0) continue;
            a = ao * ai / 256;
            hr_blend_px(x, y, c, a > 255 ? 255 : a);
        }
}

static int hr_rr_in(int px, int py, int x0, int y0, int x1, int y1, int r)
{
    int cx, cy, dx, dy;
    if (px < x0 || px > x1 || py < y0 || py > y1) return 0;
    cx = px < x0 + r ? x0 + r : (px > x1 - r ? x1 - r : px);
    cy = py < y0 + r ? y0 + r : (py > y1 - r ? y1 - r : py);
    dx = px - cx; dy = py - cy;
    return dx * dx + dy * dy <= r * r;
}

static void hr_rr_out(int x0, int y0, int x1, int y1, int r, int lw, uint32_t c)
{
    int x, y, ri = r - lw < 0 ? 0 : r - lw;
    for (y = y0; y <= y1; y++)
        for (x = x0; x <= x1; x++)
            if (hr_rr_in(x, y, x0, y0, x1, y1, r) && !hr_rr_in(x, y, x0 + lw, y0 + lw, x1 - lw, y1 - lw, ri)) hr_px(x, y, c);
}

static void hr_rr_fill(int x0, int y0, int x1, int y1, int r, uint32_t c)
{
    int x, y;
    for (y = y0; y <= y1; y++)
        for (x = x0; x <= x1; x++)
            if (hr_rr_in(x, y, x0, y0, x1, y1, r)) hr_px(x, y, c);
}

/* triangulo: dir 0 = apunta arriba, 1 = abajo, 2 = izquierda, 3 = derecha; (cx,cy) = centro, s = tamano */
static void hr_tri(int cx, int cy, int s, int dir, uint32_t c)
{
    int i;
    for (i = 0; i < s; i++) {
        int half = i * s / (2 * s) + (i + 1) / 2;       /* ancho crece de 0 a ~s en s pasos */
        if (dir == 0) hr_rect(cx - half, cy - s / 2 + i, half * 2 + 1, 1, c);
        else if (dir == 1) hr_rect(cx - half, cy + s / 2 - i, half * 2 + 1, 1, c);
        else if (dir == 2) hr_rect(cx - s / 2 + i, cy - half, 1, half * 2 + 1, c);
        else hr_rect(cx + s / 2 - i, cy - half, 1, half * 2 + 1, c);
    }
}

/* ---- texto ---- */
static int hr_u8next(const char **ps)
{
    const unsigned char *s = (const unsigned char *)*ps;
    int c = s[0];
    if (c == 0) return 0;
    if (c < 0x80) { *ps += 1; return c; }
    if ((c & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) { *ps += 2; return ((c & 0x1F) << 6) | (s[1] & 0x3F); }
    if ((c & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) { *ps += 3; return ((c & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F); }
    if ((c & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) { *ps += 4; return '?'; }
    *ps += 1;
    return '?';
}

static const HrGlyph *hr_find(const HrFace *f, int cp)
{
    int i;
    for (i = 0; i < f->n; i++) if (f->g[i].cp == cp) return &f->g[i];
    return NULL;
}

/* glifo para cp; si la cara no lo trae prueba la mayuscula y luego '?' */
static const HrGlyph *hr_glyph(const HrFace *f, int cp)
{
    const HrGlyph *g = hr_find(f, cp);
    if (g) return g;
    if ((cp >= 'a' && cp <= 'z') || (cp >= 0xE0 && cp <= 0xFE && cp != 0xF7)) { g = hr_find(f, cp - 32); if (g) return g; }
    if (cp == '_') { g = hr_find(f, '-'); if (g) return g; }
    if (cp == '[') { g = hr_find(f, '('); if (g) return g; }
    if (cp == ']') { g = hr_find(f, ')'); if (g) return g; }
    return hr_find(f, '?');
}

static int hr_tw(int face, const char *s, int sp)
{
    const HrFace *f = &g_hf[face];
    int w = 0, cnt = 0, cp;
    while ((cp = hr_u8next(&s)) != 0) {
        const HrGlyph *g = hr_glyph(f, cp);
        w += (g ? g->adv : 6) + sp;
        cnt++;
    }
    return cnt ? w - sp : 0;
}

/* anc: [0] = 'l' izquierda, 'c' centro, 'r' derecha; [1] = 'm' (y = linea media del texto) o 't' (y = tope: linea del ascendente) */
static void hr_text(int face, int x, int y, const char *s, uint32_t col, const char *anc, int sp)
{
    const HrFace *f = &g_hf[face];
    int base, cp;
    if (anc[0] == 'c') x -= hr_tw(face, s, sp) / 2;
    else if (anc[0] == 'r') x -= hr_tw(face, s, sp);
    base = anc[1] == 't' ? y + f->asc : y + f->mid;
    while ((cp = hr_u8next(&s)) != 0) {
        const HrGlyph *g = hr_glyph(f, cp);
        if (!g) { x += 6 + sp; continue; }
        if (g->w && g->h) {
            const uint8_t *bm = f->bm + g->off;
            int gx = x + g->xo, gy = base + g->yo, r, cc;
            for (r = 0; r < g->h; r++) {
                int py = gy + r;
                if (py < 0 || py >= HR_H) continue;
                for (cc = 0; cc < g->w; cc++) {
                    int px = gx + cc, i = r * g->w + cc, nib, a;
                    if (px < 0 || px >= HR_W) continue;
                    nib = (i & 1) ? (bm[i >> 1] & 15) : (bm[i >> 1] >> 4);
                    if (!nib) continue;
                    a = nib * 17;
                    g_hr[py * HR_W + px] = hr_mix(g_hr[py * HR_W + px], col, a);
                }
            }
        }
        x += g->adv + sp;
    }
}

/* Copia src en dst acortando con "..." para que quepa en maxw pixeles con la cara 'face' */
static void hr_fit(int face, const char *src, int maxw, char *dst, size_t cap)
{
    size_t n = strlen(src), k;
    if (cap == 0) return;
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n); dst[n] = 0;
    if (hr_tw(face, dst, 0) <= maxw) return;
    k = n;
    while (k > 0) {
        k--;
        while (k > 0 && (((unsigned char)dst[k]) & 0xC0) == 0x80) k--;       /* no cortar en medio de un caracter UTF-8 */
        if (k + 4 > cap) continue;
        memcpy(dst, src, k);
        memcpy(dst + k, "...", 4);
        if (hr_tw(face, dst, 0) <= maxw) return;
    }
    snprintf(dst, cap, "...");
}

/* Reparte texto en lineas de hasta maxw pixeles (por palabras). Devuelve cuantas lineas escribio en out[i] (cap caracteres cada una). */
static int hr_wrap(int face, const char *src, int maxw, char out[][64], int maxlines)
{
    int nl = 0;
    char cur[64];
    const char *p = src;
    cur[0] = 0;
    while (*p && nl < maxlines) {
        char word[48];
        int wl = 0;
        char trial[128];
        while (*p == ' ') p++;
        while (*p && *p != ' ' && wl < (int)sizeof word - 1) word[wl++] = *p++;
        word[wl] = 0;
        if (!wl) break;
        if (cur[0]) snprintf(trial, sizeof trial, "%s %s", cur, word); else snprintf(trial, sizeof trial, "%s", word);
        if (hr_tw(face, trial, 0) <= maxw || !cur[0]) snprintf(cur, sizeof cur, "%s", trial);
        else { snprintf(out[nl++], 64, "%s", cur); snprintf(cur, sizeof cur, "%s", word); }
    }
    if (cur[0] && nl < maxlines) snprintf(out[nl++], 64, "%s", cur);
    return nl;
}

/* ---- fondo: cielo (160x90 ampliado), estrellas y montanas ---- */
static uint32_t hr_rng(uint32_t *s) { *s = *s * 1664525u + 1013904223u; return *s >> 8; }

static void hr_ridge(uint32_t *buf, int y0, int amp, uint32_t col, uint32_t seed)
{
    uint32_t s = seed;
    int px = 0, py = y0 - (int)(hr_rng(&s) % (uint32_t)(amp + 1));
    while (px < HR_W) {
        int nx = px + 40 + (int)(hr_rng(&s) % 51u), ny = y0 - (int)(hr_rng(&s) % (uint32_t)(amp + 1)), x;
        for (x = px; x < nx && x < HR_W; x++) {
            int yy = py + (ny - py) * (x - px) / (nx - px), y;
            if (yy < 0) yy = 0;
            for (y = yy; y < HR_H; y++) buf[y * HR_W + x] = col;
        }
        px = nx; py = ny;
    }
}

static int hr_build_sky(void)
{
    size_t cap = hr_b64_len(hr_sky_b64), n;
    uint8_t *lo = (uint8_t *)malloc(cap);
    static int xi[HR_W], xf[HR_W];
    int x, y, i;
    uint32_t seed = 11;
    if (!lo) return 0;
    n = hr_b64_decode(hr_sky_b64, lo, cap);
    if (n < 160 * 90 * 3) { free(lo); return 0; }
    {   /* v0.3: fondo propio; el cielo viejo solo queda de respaldo si la imagen no se puede leer */
        size_t bc = hr_b64_len(mg_bg_b64), bn;
        uint8_t *pb = (uint8_t *)malloc(bc);
        uint32_t *px = NULL;
        int pw = 0, ph = 0;
        if (pb) {
            bn = hr_b64_decode(mg_bg_b64, pb, bc);
            if (!hr_png_decode(pb, bn, &px, &pw, &ph) && pw == HR_W && ph == HR_H) {
                int bx, by;
                memcpy(g_hr_main, px, sizeof g_hr_main);
                /* pantallas internas: fondo tranquilo = el degradado oscuro del centro (sin rotulo ni personajes), con la rejilla de arriba y de abajo */
                for (by = 0; by < HR_H; by++) {
                    int ys = by < 214 ? 214 : (by > 552 ? 552 : by), wt, wb, w, sr = 0, sg = 0, sb = 0, cnt = 0;
                    for (bx = 400; bx < 880; bx++) { uint32_t p = px[ys * HR_W + bx]; sr += (int)((p >> 16) & 255); sg += (int)((p >> 8) & 255); sb += (int)(p & 255); cnt++; }
                    sr /= cnt; sg /= cnt; sb /= cnt;
                    wt = (by - 34) * 256 / 16; if (wt < 0) wt = 0; if (wt > 256) wt = 256;
                    wb = 256 - (by - 540) * 256 / 22; if (wb < 0) wb = 0; if (wb > 256) wb = 256;
                    w = wt < wb ? wt : wb;
                    for (bx = 0; bx < HR_W; bx++) {
                        uint32_t p = px[by * HR_W + bx];
                        int r = ((int)((p >> 16) & 255) * (256 - w) + sr * w) >> 8, g = ((int)((p >> 8) & 255) * (256 - w) + sg * w) >> 8, b2 = ((int)(p & 255) * (256 - w) + sb * w) >> 8;
                        r = r * 4 / 5; g = g * 4 / 5; b2 = b2 * 4 / 5;
                        g_hr_sky[by * HR_W + bx] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b2;
                    }
                }
                g_mg_bg_ok = 1;
                free(px); free(pb); free(lo);
                return 1;
            }
            free(px); free(pb);
        }
    }
    for (x = 0; x < HR_W; x++) {
        float sx = ((float)x + 0.5f) * 160.0f / (float)HR_W - 0.5f;
        if (sx < 0.0f) sx = 0.0f;
        xi[x] = (int)sx; if (xi[x] > 158) xi[x] = 158;
        xf[x] = (int)((sx - (float)xi[x]) * 256.0f); if (xf[x] > 256) xf[x] = 256;
    }
    for (y = 0; y < HR_H; y++) {
        float sy = ((float)y + 0.5f) * 90.0f / (float)HR_H - 0.5f;
        int iy, fy;
        const uint8_t *r0, *r1;
        if (sy < 0.0f) sy = 0.0f;
        iy = (int)sy; if (iy > 88) iy = 88;
        fy = (int)((sy - (float)iy) * 256.0f); if (fy > 256) fy = 256;
        r0 = lo + (size_t)iy * 160 * 3; r1 = r0 + 160 * 3;
        for (x = 0; x < HR_W; x++) {
            int c, v[3];
            for (c = 0; c < 3; c++) {
                int a = r0[xi[x] * 3 + c] * (256 - xf[x]) + r0[(xi[x] + 1) * 3 + c] * xf[x];
                int b = r1[xi[x] * 3 + c] * (256 - xf[x]) + r1[(xi[x] + 1) * 3 + c] * xf[x];
                v[c] = (a * (256 - fy) + b * fy + 32768) >> 16;
                if (v[c] > 255) v[c] = 255;
            }
            g_hr_sky[y * HR_W + x] = 0xFF000000u | ((uint32_t)v[0] << 16) | ((uint32_t)v[1] << 8) | (uint32_t)v[2];
        }
    }
    free(lo);
    for (i = 0; i < 220; i++) {
        int sx = (int)(hr_rng(&seed) % HR_W), sy = (int)(hr_rng(&seed) % 504), b = 100 + (int)(hr_rng(&seed) % 156);
        g_hr_sky[sy * HR_W + sx] = 0xFF000000u | ((uint32_t)b << 16) | ((uint32_t)b << 8) | 255u;
        if (hr_rng(&seed) % 100 < 6) {
            int k;
            for (k = -3; k <= 3; k++) {
                if (sx + k >= 0 && sx + k < HR_W) g_hr_sky[sy * HR_W + sx + k] = 0xFFD2E1FFu;
                if (sy + k >= 0 && sy + k < HR_H) g_hr_sky[(sy + k) * HR_W + sx] = 0xFFD2E1FFu;
            }
        }
    }
    hr_ridge(g_hr_sky, 640, 50, 0xFF0E1A3Cu, 1u);
    hr_ridge(g_hr_sky, 672, 36, 0xFF060A1Eu, 2u);
    return 1;
}

/* Prepara fuentes y fondo la primera vez. 1 = listo. Si falla, nunca se vuelve a intentar (se usa el dibujo viejo). */
static void mg_load_icons(void)
{
    size_t bc = hr_b64_len(mg_icons_b64), bn;
    uint8_t *pb = (uint8_t *)malloc(bc);
    int pw = 0, ph = 0;
    if (!pb) return;
    bn = hr_b64_decode(mg_icons_b64, pb, bc);
    if (!hr_png_decode(pb, bn, &g_mg_ic, &pw, &ph) && pw == 480 && ph == 80) g_mg_ic_ok = 1;
    else { free(g_mg_ic); g_mg_ic = NULL; }
    free(pb);
}

static int hr_prepare(void)
{
    if (g_hr_ready) return 1;
    if (g_hr_fail) return 0;
    if (!hr_load_faces() || !hr_build_sky()) { g_hr_fail = 1; logf_("AVISO: no pude preparar los menus a 1280x720: uso el dibujo de siempre"); return 0; }
    mg_load_icons();
    g_hr_ready = 1;
    logf_("menus 1280x720: fuentes y fondo listos (fondo propio %d, iconos %d)", g_mg_bg_ok, g_mg_ic_ok);
    return 1;
}

static int hr_platform_ok(void);          /* PS3: render por CPU y pantalla >= 640x360; PC: siempre */
static int hr_usable(void) { return hr_platform_ok() && hr_prepare(); }

static void hr_begin(void)
{
    memcpy(g_hr, g_hr_sky, sizeof g_hr);
    g_hr_on = 1;
}

static void hr_begin_main(void)
{
    memcpy(g_hr, g_mg_bg_ok ? g_hr_main : g_hr_sky, sizeof g_hr);
    g_hr_on = 1;
}

/* Copia g_hr al buffer de pantalla (dw x dh). A 1280x720 es una copia directa; con otra resolucion se escala sin deformar. */
static void hr_blit_display(uint32_t *dst, int dw, int dh) __attribute__((unused));
static void hr_blit_display(uint32_t *dst, int dw, int dh)
{
    int y;
    if (dw == HR_W && dh == HR_H) { memcpy(dst, g_hr, sizeof g_hr); return; }
    {
        int oh = dh, ow = dh * 16 / 9, ox, x;
        static int cm[2048];
        if (ow > dw) { ow = dw; oh = dw * 9 / 16; }
        if (ow > 2048) ow = 2048;
        ox = (dw - ow) / 2;
        memset(dst, 0, (size_t)dw * (size_t)dh * 4);
        for (x = 0; x < ow; x++) cm[x] = x * HR_W / ow;
        for (y = 0; y < oh; y++) {
            const uint32_t *src = &g_hr[(y * HR_H / oh) * HR_W];
            uint32_t *d = dst + (size_t)(y + (dh - oh) / 2) * dw + ox;
            for (x = 0; x < ow; x++) d[x] = src[cm[x]];
        }
    }
}

/* ---- elementos de interfaz ---- */
static void hr_glow(int x, int y, int w, int h, uint32_t col)
{
    int k;
    for (k = 22; k >= 1; k--) {
        int a = 72 * (22 - k) * (22 - k) / (22 * 22);
        hr_rect_a(x - k, y - k, w + 2 * k, 1, col, a);                 /* arriba */
        hr_rect_a(x - k, y + h + k - 1, w + 2 * k, 1, col, a);         /* abajo */
        hr_rect_a(x - k, y - k + 1, 1, h + 2 * k - 2, col, a);         /* izquierda */
        hr_rect_a(x + w + k - 1, y - k + 1, 1, h + 2 * k - 2, col, a); /* derecha */
    }
}

/* tarjeta con dos esquinas cortadas (arriba a la izquierda y abajo a la derecha) */
static void hr_card(int x, int y, int w, int h, int c, int sel)
{
    uint32_t fill = sel ? HC_SEL : HC_CARD, line = sel ? HC_CY : HC_LINE;
    int lw = sel ? 3 : 2, dy;
    if (c > 18) c = 18;
    if (sel) hr_glow(x, y, w, h, HC_CY);
    for (dy = 0; dy < h; dy++) {                      /* v0.3: las 4 esquinas cortadas (placa), distinto de SilverSky */
        int inset = dy < c ? c - dy : (dy > h - c ? dy - (h - c) : 0);
        hr_rect(x + inset, y + dy, w - 2 * inset, 1, fill);
    }
    hr_line(x + c, y, x + w - c, y, lw, line);
    hr_line(x + w - c, y, x + w, y + c, lw, line);
    hr_line(x + w, y + c, x + w, y + h - c, lw, line);
    hr_line(x + w, y + h - c, x + w - c, y + h, lw, line);
    hr_line(x + w - c, y + h, x + c, y + h, lw, line);
    hr_line(x + c, y + h, x, y + h - c, lw, line);
    hr_line(x, y + h - c, x, y + c, lw, line);
    hr_line(x, y + c, x + c, y, lw, line);
}

typedef struct { int kind; const char *label; } HrBtn;     /* kind: 0 = X (azul), 1 = O (rojo), 2 = START, 3 = CUADRADO, 4 = TRIANGULO, 5 = R1 */

static void hr_btns(const HrBtn *b, int n, const char *hint)
{
    int i, x = 140;
    for (i = 0; i < n; i++) {
        int tx;
        if (b[i].kind == 5) {                                   /* v0.3.7: R1 */
            hr_rr_fill(x - 12, 660, x + 32, 692, 16, 0xFFFFFFFFu);
            hr_rr_fill(x - 10, 662, x + 30, 690, 14, 0xFF3C4678u);
            hr_text(HF_OM13, x + 10, 676, "R1", HC_WHITE, "cm", 0);
            tx = x + 46;
        } else if (b[i].kind == 2) {
            hr_rr_fill(x - 12, 660, x + 54, 692, 16, 0xFFFFFFFFu);
            hr_rr_fill(x - 10, 662, x + 52, 690, 14, 0xFF3C4678u);
            hr_text(HF_OM13, x + 21, 676, "START", HC_WHITE, "cm", 0);
            tx = x + 68;
        } else {
            hr_disc(x, 676, 17, HC_WHITE);
            hr_disc(x, 676, 15, b[i].kind == 0 ? HC_BX : b[i].kind == 1 ? HC_BO : b[i].kind == 3 ? 0xFFC8559Bu : 0xFF2E9E78u);
            if (b[i].kind == 0) { hr_line(x - 6, 670, x + 6, 682, 3, HC_WHITE); hr_line(x - 6, 682, x + 6, 670, 3, HC_WHITE); }   /* X */
            else if (b[i].kind == 3) {                                                                                         /* cuadrado */
                hr_line(x - 7, 669, x + 7, 669, 3, HC_WHITE); hr_line(x + 7, 669, x + 7, 683, 3, HC_WHITE);
                hr_line(x + 7, 683, x - 7, 683, 3, HC_WHITE); hr_line(x - 7, 683, x - 7, 669, 3, HC_WHITE);
            } else if (b[i].kind == 4) {                                                                                       /* triangulo */
                hr_line(x, 667, x + 8, 682, 3, HC_WHITE); hr_line(x + 8, 682, x - 8, 682, 3, HC_WHITE); hr_line(x - 8, 682, x, 667, 3, HC_WHITE);
            }
            else hr_ring(x, 676, 8, 3, HC_WHITE);                                                                              /* O redonda */
            tx = x + 28;
        }
        hr_text(HF_OM16, tx, 676, b[i].label, HC_SIL, "lm", 0);
        x = tx + hr_tw(HF_OM16, b[i].label, 0) + 70;
    }
    if (hint && hint[0]) hr_text(HF_MS13, x, 676, hint, HC_DIM, "lm", 0);
    hr_text(HF_OM14, 1160, 676, "V0.3.5", HC_DIM, "rm", 0);
}

/* encabezado de las pantallas internas: titulo grande con subrayado celeste, subtitulo y marca arriba a la derecha */
static void hr_head(const char *title, const char *sub)
{
    int tw = hr_tw(HF_H1, title, 0);
    hr_text(HF_H1, 120, 64, title, HC_SIL, "lm", 0);
    hr_line(120, 98, 120 + tw, 98, 3, HC_CY);
    if (sub && sub[0]) hr_text(HF_MS15, 120, 122, sub, HC_DIM, "lm", 0);
    hr_text(HF_OB19, 1160, 64, "MEGAGENESIS", HC_SIL, "rm", 0);
}

/* logo centrado MEGA + GENESIS con las dos rayas celestes */
static void hr_logo(int ytop)
{
    int w = hr_tw(HF_LOGO, "MEGAGENESIS", 7), x0 = 640 - w / 2, x = x0, i;
    const char *p = "MEGAGENESIS";
    char ch[2];
    ch[1] = 0;
    for (i = 0; p[i]; i++) {
        ch[0] = p[i];
        hr_text(HF_LOGO, x, ytop, ch, i < 4 ? HC_SIL : HC_CY, "lt", 0);
        x += hr_tw(HF_LOGO, ch, 0) + 7;
    }
    hr_line(x0 - 60, ytop + 40, x0 - 10, ytop + 40, 2, HC_CY);
    hr_line(x0 + w + 10, ytop + 40, x0 + w + 60, ytop + 40, 2, HC_CY);
}

/* v0.3: iconos propios (atlas 480x80); se suman al fondo oscuro, asi sirven sobre cualquier tarjeta */
static void hr_icon_old(int kind, int cx, int cy, uint32_t c);
static void mg_icon(int kind, int cx, int cy, int pct, int gray)
{
    int x, y, x0 = cx - 40, y0 = cy - 40;
    if (kind < 0 || kind > 5) return;
    for (y = 0; y < 80; y++) {
        int py = y0 + y;
        if (py < 0 || py >= HR_H) continue;
        for (x = 0; x < 80; x++) {
            int pxx = x0 + x, dr, dg, db, r, g, b;
            uint32_t s, d;
            if (pxx < 0 || pxx >= HR_W) continue;
            s = g_mg_ic[y * 480 + kind * 80 + x]; d = g_hr[py * HR_W + pxx];
            dr = (int)((s >> 16) & 255) - 8; dg = (int)((s >> 8) & 255) - 12; db = (int)(s & 255) - 40;
            if (dr < 0) dr = 0;
            if (dg < 0) dg = 0;
            if (db < 0) db = 0;
            if (gray) { int m = (dr + dg + db) / 3; dr = dg = db = m; }
            dr = dr * pct / 100; dg = dg * pct / 100; db = db * pct / 100;
            r = (int)((d >> 16) & 255) + dr; g = (int)((d >> 8) & 255) + dg; b = (int)(d & 255) + db;
            if (r > 255) r = 255;
            if (g > 255) g = 255;
            if (b > 255) b = 255;
            g_hr[py * HR_W + pxx] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
    }
}
static void hr_icon(int kind, int cx, int cy, uint32_t c)
{
    if (!g_mg_ic_ok) { hr_icon_old(kind, cx, cy, c); return; }
    if (c == HC_CY) mg_icon(kind, cx, cy, 100, 0);
    else if (c == HC_LOCKS) mg_icon(kind, cx, cy, 45, 1);
    else if (c == HC_LOCK) mg_icon(kind, cx, cy, 30, 1);
    else mg_icon(kind, cx, cy, 72, 0);
}

/* iconos de las tarjetas del menu principal */
enum { HI_CART, HI_PLUS, HI_LINK, HI_PAD, HI_FOUR, HI_GEAR };
static void hr_icon_old(int kind, int cx, int cy, uint32_t c)
{
    int k;
    switch (kind) {
    case HI_CART:
        hr_rr_out(cx - 26, cy - 30, cx + 26, cy + 30, 8, 4, c);
        hr_rr_out(cx - 16, cy - 20, cx + 16, cy + 2, 0, 3, c);
        hr_rect(cx - 14, cy + 14, 29, 9, c);
        break;
    case HI_PLUS:
        hr_ring(cx, cy, 30, 4, c);
        hr_line(cx - 14, cy, cx + 14, cy, 4, c);
        hr_line(cx, cy - 14, cx, cy + 14, 4, c);
        break;
    case HI_LINK:
        hr_rr_out(cx - 34, cy - 14, cx + 6, cy + 14, 14, 4, c);
        hr_rr_out(cx - 6, cy - 14, cx + 34, cy + 14, 14, 4, c);
        break;
    case HI_PAD:
        hr_rr_out(cx - 34, cy - 18, cx + 34, cy + 20, 16, 4, c);
        hr_line(cx - 20, cy, cx - 8, cy, 4, c);
        hr_line(cx - 14, cy - 6, cx - 14, cy + 6, 4, c);
        hr_disc(cx + 12, cy, 4, c);
        hr_disc(cx + 24, cy - 6, 4, c);
        break;
    case HI_FOUR:
        hr_ring(cx - 18, cy - 18, 9, 4, c); hr_ring(cx + 18, cy - 18, 9, 4, c);
        hr_ring(cx - 18, cy + 18, 9, 4, c); hr_ring(cx + 18, cy + 18, 9, 4, c);
        break;
    default:
        hr_ring(cx, cy, 14, 4, c);
        for (k = 0; k < 8; k++) {
            static const int dxs[8] = { 10, 7, 0, -7, -10, -7, 0, 7 }, dys[8] = { 0, 7, 10, 7, 0, -7, -10, -7 };
            hr_line(cx + dxs[k] * 22 / 10, cy + dys[k] * 22 / 10, cx + dxs[k] * 32 / 10, cy + dys[k] * 32 / 10, 6, c);
        }
        hr_ring(cx, cy, 24, 4, c);
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Plataforma: video, mando                                            */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* Audio (v1.5)                                                        */
/* El nucleo entrega PCM de 16 bits estereo. Se re-muestrea a 48 kHz con un ajuste fino de   */
/* velocidad (maximo +-1 %) para seguir el reloj de la consola, y se escribe en el anillo de */
/* bloques de libaudio. Ninguna espera es bloqueante: si algo falla, el juego sigue sin sonido. */
/* ------------------------------------------------------------------ */
#define AU_BLK       256            /* muestras por bloque (AUDIO_BLOCK_SAMPLES) */
#define AU_NBLK      32             /* bloques del anillo (AUDIO_BLOCK_32, ~170 ms) */
#define AU_TARGET    8              /* bloques por delante que intento mantener (~43 ms) */
#define AU_PRIME     6              /* tras un corte, relleno con silencio hasta este nivel */
#define AU_URGENT    2              /* si no hay audio, mantengo al menos esto con silencio */
#define AU_QCAP      8192           /* cola de entrada (cuadros estereo) */
#define AU_OUT_RATE  48000.0
#define AU_FILL_T    (AU_TARGET * AU_BLK + 800.0)

static int      g_au_on;                    /* 1 = audio activo */
static double   g_au_inrate = 48000.0;      /* frecuencia que entrega el nucleo */
static int16_t  g_aq[AU_QCAP * 2];
static unsigned g_aq_head, g_aq_cnt;        /* cola circular de entrada (cuadros) */
static double   g_aq_pos;                   /* posicion fraccionaria respecto a head */
static float    g_au_ll, g_au_lr;           /* ultima muestra emitida (para el fundido a silencio) */
static int      g_au_queued;                /* bloques escritos por delante de la lectura */
static int      g_au_reprime;
static uint32_t g_au_lastrd, g_au_lastpush, g_au_lastpump, g_au_logt;
static uint32_t g_au_blocks, g_au_under, g_au_drop;
static double   g_au_step_s = 1.0;          /* paso suavizado */

#ifdef NESNET_PS3
static u32  g_au_port;
static audioPortConfig g_au_cfg;
static sys_event_queue_t g_au_q;
static sys_ipc_key_t g_au_key;
static int  g_au_init, g_au_portok, g_au_qok, g_au_started;

static uint32_t au_hw_readidx(void) { return (uint32_t)(*(volatile u64 *)(uintptr_t)g_au_cfg.readIndex); }
static float *au_hw_block(uint32_t i) { return (float *)(uintptr_t)g_au_cfg.audioDataStart + (size_t)i * AU_BLK * 2; }
static void au_hw_poll(void) { if (g_au_qok) sysEventQueueDrain(g_au_q); }

static void au_close(void)
{
    g_au_on = 0;
    if (g_au_started) { audioPortStop(g_au_port); g_au_started = 0; }
    if (g_au_qok) { audioRemoveNotifyEventQueue(g_au_key); sysEventQueueDestroy(g_au_q, 0); g_au_qok = 0; }
    if (g_au_portok) { audioPortClose(g_au_port); g_au_portok = 0; }
    if (g_au_init) { audioQuit(); g_au_init = 0; }
}
#else
static uint32_t au_hw_readidx(void) { return 0; }
static float *au_hw_block(uint32_t i) { static float b[AU_BLK * 2]; (void)i; return b; }
static void au_hw_poll(void) {}
static void au_close(void) {}
#endif

/* AUDIO-GENERIC-BEGIN */
static int      g_volume = 100;        /* v1.9: volumen 0..100 (100 = igual que siempre) */
static void au_reset(void)
{
    g_aq_head = 0; g_aq_cnt = 0; g_aq_pos = 0.0;
}

/* Recibe PCM del nucleo (se llama desde retro_run) */
static void au_push(const int16_t *d, size_t frames)
{
    size_t i;
    if (!g_au_on || !frames) return;
    g_au_lastpush = now_ms();
    if (frames > AU_QCAP) { d += (frames - AU_QCAP) * 2; frames = AU_QCAP; }
    if (g_aq_cnt + frames > AU_QCAP) {              /* la cola se llena: descarto lo mas viejo */
        unsigned over = (unsigned)(g_aq_cnt + frames - AU_QCAP);
        if (over > g_aq_cnt) over = g_aq_cnt;
        g_aq_head = (g_aq_head + over) % AU_QCAP;
        g_aq_cnt -= over;
        g_aq_pos -= (double)over;
        if (g_aq_pos < 0.0) g_aq_pos = 0.0;
        g_au_drop++;
    }
    for (i = 0; i < frames; i++) {
        unsigned w = (g_aq_head + g_aq_cnt) % AU_QCAP;
        if (g_volume >= 100) {                      /* volumen normal: las muestras pasan sin tocarse (igual que antes) */
            g_aq[w * 2]     = d[i * 2];
            g_aq[w * 2 + 1] = d[i * 2 + 1];
        } else {                                    /* v1.9: volumen bajado desde OPCIONES > SONIDO */
            g_aq[w * 2]     = (int16_t)((int)d[i * 2]     * g_volume / 100);
            g_aq[w * 2 + 1] = (int16_t)((int)d[i * 2 + 1] * g_volume / 100);
        }
        g_aq_cnt++;
    }
}

/* Paso de lectura de la entrada por cada muestra de salida: nominal +- 1 %, segun cuanto audio
 * hay acumulado (en la cola de salida + en la de entrada) respecto al objetivo. */
static double au_calc_step(void)
{
    double base = g_au_inrate / AU_OUT_RATE;
    double fill = (double)g_au_queued * AU_BLK + (double)g_aq_cnt / base;
    double e = (fill - AU_FILL_T) / AU_FILL_T;
    double s;
    if (e > 1.0) e = 1.0; else if (e < -1.0) e = -1.0;
    s = base * (1.0 + 0.01 * e);
    g_au_step_s += 0.05 * (s - g_au_step_s);
    if (g_au_step_s > base * 1.01) g_au_step_s = base * 1.01;
    if (g_au_step_s < base * 0.99) g_au_step_s = base * 0.99;
    return g_au_step_s;
}

static void au_silence_block(float *o)
{
    int i;
    for (i = 0; i < AU_BLK; i++) {
        g_au_ll *= 0.995f; g_au_lr *= 0.995f;
        if (g_au_ll > -1e-6f && g_au_ll < 1e-6f) g_au_ll = 0.0f;
        if (g_au_lr > -1e-6f && g_au_lr < 1e-6f) g_au_lr = 0.0f;
        o[i * 2] = g_au_ll; o[i * 2 + 1] = g_au_lr;
    }
}

/* Un bloque real: interpolacion lineal entre muestras de entrada. El que llama garantiza que
 * hay suficiente entrada (au_need). */
static int au_need(double step) { return (int)(g_aq_pos + AU_BLK * step) + 2; }

static void au_real_block(float *o, double step)
{
    int i, n;
    for (i = 0; i < AU_BLK; i++) {
        int k = (int)g_aq_pos;
        double fr = g_aq_pos - (double)k;
        unsigned a = (g_aq_head + (unsigned)k) % AU_QCAP, b = (g_aq_head + (unsigned)k + 1) % AU_QCAP;
        double l = (double)g_aq[a * 2]     + ((double)g_aq[b * 2]     - (double)g_aq[a * 2])     * fr;
        double r = (double)g_aq[a * 2 + 1] + ((double)g_aq[b * 2 + 1] - (double)g_aq[a * 2 + 1]) * fr;
        g_au_ll = (float)(l / 32768.0); g_au_lr = (float)(r / 32768.0);
        o[i * 2] = g_au_ll; o[i * 2 + 1] = g_au_lr;
        g_aq_pos += step;
    }
    n = (int)g_aq_pos;
    if (n > (int)g_aq_cnt) n = (int)g_aq_cnt;
    g_aq_head = (g_aq_head + (unsigned)n) % AU_QCAP;
    g_aq_cnt -= (unsigned)n;
    g_aq_pos -= (double)n;
    if (g_aq_pos < 0.0) g_aq_pos = 0.0;
}

/* Se llama muy seguido (desde pump()): repone bloques en el anillo segun avance el reloj de audio */
static void au_pump(void)
{
    uint32_t rd, now;
    int d, idle, guard = 0;
    double step;
    if (!g_au_on) return;
    now = now_ms();
    idle = (uint32_t)(now - g_au_lastpush) > 500;
    au_hw_poll();
    if (g_au_lastpump && (uint32_t)(now - g_au_lastpump) > 120) {
        /* el programa estuvo detenido: el anillo pudo dar la vuelta; lo dejo en silencio y empiezo de nuevo */
        int j;
        for (j = 0; j < AU_NBLK; j++) memset(au_hw_block((uint32_t)j), 0, AU_BLK * 2 * sizeof(float));
        g_au_queued = 0; g_au_reprime = 1;
        g_au_lastrd = au_hw_readidx() % AU_NBLK;
        if (!idle) g_au_under++;
    }
    g_au_lastpump = now;
    rd = au_hw_readidx() % AU_NBLK;
    d = (int)((rd + AU_NBLK - g_au_lastrd) % AU_NBLK);
    if (d > 0) {
        int j;
        for (j = 0; j < d; j++) memset(au_hw_block((g_au_lastrd + (uint32_t)j) % AU_NBLK), 0, AU_BLK * 2 * sizeof(float));
        if (d > g_au_queued) { if (!idle) { g_au_under++; g_au_reprime = 1; } g_au_queued = 0; }
        else g_au_queued -= d;
        g_au_lastrd = rd;
    }
    step = au_calc_step();
    while (g_au_queued < AU_TARGET && guard++ < AU_NBLK) {
        float *o = au_hw_block((rd + 1 + (uint32_t)g_au_queued) % AU_NBLK);
        if (g_au_reprime && g_au_queued < AU_PRIME) {
            au_silence_block(o);
            if (g_au_queued + 1 >= AU_PRIME) g_au_reprime = 0;
        } else if ((int)g_aq_cnt >= au_need(step)) {
            au_real_block(o, step);
            g_au_blocks++;
        } else if (g_au_queued < AU_URGENT) {
            au_silence_block(o);
        } else break;
        g_au_queued++;
    }
    if (!idle && (uint32_t)(now - g_au_logt) >= 2000) {
        g_au_logt = now;
        logf_("audio: bloques=%u cortes=%u descartes=%u cola=%d entrada=%u paso=%d/10000",
              (unsigned)g_au_blocks, (unsigned)g_au_under, (unsigned)g_au_drop,
              g_au_queued, (unsigned)g_aq_cnt, (int)(step * 10000.0));
    }
}
/* AUDIO-GENERIC-END */

#ifdef NESNET_PS3
static void au_open(void)
{
    audioPortParam pr;
    s32 r;
    g_au_on = 0;
    if (!g_cfg.audio) { logf_("audio: apagado (audio=off o R2 al abrir)"); return; }
    logf_("audio: llamando a audioInit...");
    r = audioInit();
    logf_("audio: audioInit=%08x", (unsigned)r);
    if (r != 0) return;
    g_au_init = 1;
    memset(&pr, 0, sizeof pr);
    pr.numChannels = AUDIO_PORT_2CH;
    pr.numBlocks   = AUDIO_BLOCK_32;
    pr.attrib      = AUDIO_PORT_INITLEVEL;
    pr.level       = 1.0f;
    logf_("audio: llamando a audioPortOpen...");
    r = audioPortOpen(&pr, &g_au_port);
    logf_("audio: audioPortOpen=%08x puerto=%u", (unsigned)r, (unsigned)g_au_port);
    if (r != 0) { au_close(); return; }
    g_au_portok = 1;
    r = audioGetPortConfig(g_au_port, &g_au_cfg);
    logf_("audio: config=%08x bloques=%u canales=%u indice=%08x datos=%08x", (unsigned)r,
          (unsigned)g_au_cfg.numBlocks, (unsigned)g_au_cfg.channelCount,
          (unsigned)g_au_cfg.readIndex, (unsigned)g_au_cfg.audioDataStart);
    if (r != 0 || g_au_cfg.numBlocks != AU_NBLK || g_au_cfg.channelCount != 2 ||
        !g_au_cfg.readIndex || !g_au_cfg.audioDataStart) {
        logf_("AVISO: el puerto de audio no tiene el formato esperado; sigo sin sonido");
        au_close(); return;
    }
    r = audioCreateNotifyEventQueue(&g_au_q, &g_au_key);
    logf_("audio: cola de eventos=%08x", (unsigned)r);
    if (r == 0) {
        g_au_qok = 1;
        r = audioSetNotifyEventQueue(g_au_key);
        logf_("audio: audioSetNotifyEventQueue=%08x", (unsigned)r);
        sysEventQueueDrain(g_au_q);
    } else {
        logf_("AVISO: sin cola de eventos de audio; sigo leyendo el indice directamente");
    }
    { int i; for (i = 0; i < AU_NBLK; i++) memset(au_hw_block((uint32_t)i), 0, AU_BLK * 2 * sizeof(float)); }
    g_au_lastrd = au_hw_readidx() % AU_NBLK;
    g_au_queued = 0; g_au_reprime = 1; g_au_lastpush = 0; g_au_lastpump = 0;
    logf_("audio: llamando a audioPortStart...");
    r = audioPortStart(g_au_port);
    logf_("audio: audioPortStart=%08x", (unsigned)r);
    if (r != 0) { au_close(); return; }
    g_au_started = 1;
    g_au_on = 1;
    logf_("audio: listo (anillo de %d bloques)", AU_NBLK);
}
#else
static void au_open(void) {}
#endif

/* v1.8.1: palanca izquierda como cruz. Los ejes van de 0 a 255 con el centro cerca de 128. La zona muerta es
 * amplia (50 de 128) para que un stick flojo o con deriva no mande movimientos sueltos. Funcion pura: se
 * puede probar en PC. Devuelve -1 (izq/arriba), 0 (centro) o +1 (der/abajo) para cada eje. */
#define STICK_DEAD 50
static int stick_axis(unsigned v)
{
    if (v < 128u - STICK_DEAD) return -1;
    if (v > 128u + STICK_DEAD) return 1;
    return 0;
}
static uint16_t stick_nes_bits(unsigned h, unsigned v)
{
    uint16_t b = 0;
    int ax = stick_axis(h), ay = stick_axis(v);
    if (ax < 0) b |= NB_LEFT;
    if (ax > 0) b |= NB_RIGHT;
    if (ay < 0) b |= NB_UP;
    if (ay > 0) b |= NB_DOWN;
    return b;
}

/* ------------------------------------------------------------------ */
/* v1.8.2: OPCIONES - mapeo de botones, turbo y pantalla               */
/* Todo esto es LOCAL. Por la red sigue viajando el estado de los botones del NES (el mensaje no cambia),   */
/* asi que el mapeo de cada jugador no hace falta enviarlo: cada consola traduce sus propios botones antes. */
/* Las funciones de esta seccion son puras (no tocan la PS3), asi que se prueban tal cual en PC.             */
/* ------------------------------------------------------------------ */
enum { PB_CROSS, PB_CIRCLE, PB_SQUARE, PB_TRIANGLE, PB_L1, PB_R1, PB_L2, PB_R2, PB_L3, PB_R3, PB_START, PB_SELECT, PB_COUNT };
#define PB_BIT(b) (1u << (b))

static int      g_screen;              /* 0 = original (pixeles cuadrados), 1 = 4:3 real, 2 = 16:9 estirada */
/* v0.2.6: la opcion de pantalla (g_screen) es solo para la imagen del JUEGO. Todos los menus y avisos (todo lo que se dibuja
 * fuera de una partida) se muestran siempre con MENU_SCREEN, asi no cambian de tamano al mover ORIGINAL / 4:3 / 16:9.
 * g_ingame = 1 solo mientras corre session_loop (el menu de R2 sobre la imagen del juego cuenta como juego). */
#define MENU_SCREEN 2                  /* 2 = 16:9 a pantalla completa (1 = 4:3 centrado, 0 = original) */
static int      g_ingame;
static int      g_netinfo;             /* info de red en partida: 0 = solo al inicio, 1 = siempre, 2 = no */
static char     g_last_rom[ROM_NAMELEN];   /* nombre del archivo de la ultima ROM elegida */
static char     g_last_code[16];           /* v0.2.5.1: ultimo codigo de sala escrito al UNIRSE (10 digitos, o vacio) */

/* Mapeo fijo (v0.1): X = B, CUADRADO = Y, O = A, TRIANGULO = X, L1/L2 = L (v0.3.5: L2 del mando 1 = captura), R1 = R, R2 = R (menos en el mando 1, donde R2 queda
 * sin funcion; el menu se abre con R3), SELECT y START. Las direcciones (cruz y palanca) ya vienen calculadas en 'dirs'. */
static uint16_t snes_bits(uint32_t btns, uint16_t dirs, int port)
{
    uint16_t b = (uint16_t)(dirs & (NB_UP | NB_DOWN | NB_LEFT | NB_RIGHT));
    if (btns & PB_BIT(PB_CROSS))    b |= NB_B;
    if (btns & PB_BIT(PB_SQUARE))   b |= NB_Y;
    if (btns & PB_BIT(PB_CIRCLE))   b |= NB_A;
    if (btns & PB_BIT(PB_TRIANGLE)) b |= NB_X;
    if (btns & PB_BIT(PB_L1)) b |= NB_L;
    if ((btns & PB_BIT(PB_L2)) && port != 0) b |= NB_L;   /* v0.3.5: en el mando 1, L2 = captura de pantalla */
    if (btns & PB_BIT(PB_R1))       b |= NB_R;
    if ((btns & PB_BIT(PB_R2)) && port != 0) b |= NB_R;
    if (btns & PB_BIT(PB_SELECT))   b |= NB_SEL;
    if (btns & PB_BIT(PB_START))    b |= NB_START;
    if ((b & NB_UP) && (b & NB_DOWN))    b &= (uint16_t)~NB_DOWN;
    if ((b & NB_LEFT) && (b & NB_RIGHT)) b &= (uint16_t)~NB_RIGHT;
    return b;
}

/* Pantalla: ancho de salida (en pixeles de la TV) para un alto de salida 'oh'.
 *   0 original  = SCR_W * z  (pixeles cuadrados, 768x720 en 720p: lo de siempre)
 *   1 4:3 real  = oh * 4 / 3 (960x720 en 720p: columnas repetidas 3 o 4 veces, el 3,75 no es entero)
 *   2 16:9      = oh * 16 / 9 (1280x720 en 720p: cada columna x5 y cada fila x3, todo entero) */
#define COLMAP_MAX 2048
/* v0.1 Sega: la imagen del nucleo (320x224, 256x192, 160x144...) se centra en el lienzo de 320x240, rodeada de negro. Para que se vea
 * GRANDE, al dibujar en la pantalla solo se toma ese rectangulo (g_vx,g_vy,g_vw,g_vh, lo fija video_cb) y se escala hasta llenar el alto.
 * El lienzo y su huella (online) no cambian: esto solo ocurre al dibujar en la TV. g_vis_use = 1 solo al dibujar un cuadro de juego. */
static int g_vx = 0, g_vy = 0, g_vw = SCR_W, g_vh = SCR_H;
static int g_vis_use;
static void vis_geom(int mode, int dw, int dh, int vw, int vh, int *pw, int *ph)
{
    int ow, oh = dh;
    if (mode == 1) ow = oh * 4 / 3;
    else if (mode == 2) ow = oh * 16 / 9;
    else ow = vw * oh / vh;                                   /* ORIGINAL: pixeles cuadrados, llena el alto */
    if (ow > dw || ow > COLMAP_MAX) { ow = dw < COLMAP_MAX ? dw : COLMAP_MAX; if (mode == 0) oh = vh * ow / vw; }
    if (oh < 1) oh = 1;
    *pw = ow; *ph = oh;
}
static const char *const screen_names[3] = { "ORIGINAL", "4:3 REAL", "16:9 ESTIRADA" };
static int screen_out_w(int mode, int dw, int oh, int z)
{
    int w;
    if (mode == 1) w = oh * 4 / 3;
    else if (mode == 2) w = oh * 16 / 9;
    else w = SCR_W * z;
    if (w > dw) w = dw;
    if (w > COLMAP_MAX) w = COLMAP_MAX;
    return w;
}

/* Dibuja el lienzo 256x240 en el buffer de pantalla 'base' (dw x dh, ARGB) centrado, escalado segun 'mode' (vertical entero z).
 * Cada 4 cuadros, DE CADA BUFFER, borra lo que queda fuera de la imagen (residuo del XMB / modo anterior); la imagen se repinta siempre.
 * fcnt = contador de cuadros de ese buffer. Version unica para la PS3 y para las pruebas de PC. */
/* v0.3.7: rellena una zona fuera de la imagen del juego: con el fondo del menu (cielo) si la pantalla es 1280x720 y el fondo ya esta
 * armado; si no, negro como antes. Solo toca el buffer de pantalla, nada del juego ni de la red. */
static void canvas_bar(uint32_t *base, int dw, int dh, int x0, int y0, int w, int h)
{
    int y;
    if (w <= 0 || h <= 0) return;
    if (g_hr_ready && dw == HR_W && dh == HR_H) {
        for (y = y0; y < y0 + h; y++) memcpy(base + (size_t)y * dw + x0, g_hr_sky + (size_t)y * HR_W + x0, (size_t)w * 4);
    } else {
        for (y = y0; y < y0 + h; y++) memset(base + (size_t)y * dw + x0, 0, (size_t)w * 4);
    }
}

static void canvas_blit_cpu(uint32_t *base, int dw, int dh, int mode, int z, const uint32_t *fb, unsigned *fcnt)
{
    static uint32_t row[COLMAP_MAX];
    static int cm[COLMAP_MAX];
    static int l_ow = -1, l_vx = -1, l_vw = -1;
    int vx = 0, vy = 0, vw = SCR_W, vh = SCR_H, ow, oh, ox, oy, x, y, last = -1;
    uint32_t *dst;
    (void)z;
    if (g_vis_use) { vx = g_vx; vy = g_vy; vw = g_vw; vh = g_vh; }
    vis_geom(mode, dw, dh, vw, vh, &ow, &oh);
    ox = (dw - ow) / 2; oy = (dh - oh) / 2;
    if (ow < 1 || ox < 0 || oy < 0 || oy + oh > dh) return;
    if (ow != l_ow || vx != l_vx || vw != l_vw) { for (x = 0; x < ow; x++) cm[x] = vx + x * vw / ow; l_ow = ow; l_vx = vx; l_vw = vw; }
    if (((*fcnt)++ & 3) == 0) {
        int below = dh - oy - oh;
        if (oy > 0) canvas_bar(base, dw, dh, 0, 0, dw, oy);
        if (below > 0) canvas_bar(base, dw, dh, 0, oy + oh, dw, below);
        if (ox > 0) {
            int right = dw - ox - ow;
            canvas_bar(base, dw, dh, 0, oy, ox, oh);
            if (right > 0) canvas_bar(base, dw, dh, ox + ow, oy, right, oh);
        }
    }
    dst = base + (size_t)oy * dw + ox;
    for (y = 0; y < oh; y++, dst += dw) {
        int sy = vy + y * vh / oh;
        if (sy != last) { const uint32_t *s = fb + sy * SCR_W; for (x = 0; x < ow; x++) row[x] = s[cm[x]]; last = sy; }
        memcpy(dst, row, (size_t)ow * 4);
    }
}

/* Guardado de las opciones: USRDIR/opciones.txt (aparte de config.txt, que el instalador puede reemplazar) */
static void opts_defaults(void)
{
    g_screen = 0;
    g_volume = 100;
    g_netinfo = 0;
    g_last_rom[0] = 0;
    g_last_code[0] = 0;
}

static void opts_save(void)
{
    char path[300], tmp[300];
    FILE *f;
    snprintf(path, sizeof path, "%s/opciones.txt", g_dir);
    snprintf(tmp, sizeof tmp, "%s/opciones.tmp", g_dir);
    f = fopen(tmp, "w");
    if (!f) { logf_("AVISO: no pude guardar opciones.txt"); return; }
    fprintf(f, "# MegaGenesis - opciones (las cambia el menu OPCIONES)\n");
    fprintf(f, "screen=%d\n", g_screen);
    fprintf(f, "volume=%d\n", g_volume);
    fprintf(f, "netinfo=%d\n", g_netinfo);
    if (g_last_rom[0]) fprintf(f, "rom=%s\n", g_last_rom);
    if (g_last_code[0]) fprintf(f, "code=%s\n", g_last_code);
    fclose(f);
    remove(path);
    if (rename(tmp, path) != 0) logf_("AVISO: no pude renombrar opciones.tmp");
}

static void opts_load(void)
{
    char path[300], line[200];
    FILE *f;
    opts_defaults();
    snprintf(path, sizeof path, "%s/opciones.txt", g_dir);
    f = fopen(path, "r");
    if (!f) { logf_("sin opciones.txt: valores por defecto"); return; }
    while (fgets(line, sizeof line, f)) {
        int v0;
        if (line[0] == '#') continue;
        if (sscanf(line, "screen=%d", &v0) == 1) {
            if (v0 >= 0 && v0 <= 2) g_screen = v0;
        } else if (sscanf(line, "volume=%d", &v0) == 1) {
            if (v0 >= 0 && v0 <= 100) g_volume = v0;
        } else if (sscanf(line, "netinfo=%d", &v0) == 1) {
            if (v0 >= 0 && v0 <= 2) g_netinfo = v0;
        } else if (!strncmp(line, "rom=", 4)) {
            size_t n = strlen(line + 4);
            while (n > 0 && (line[4 + n - 1] == '\n' || line[4 + n - 1] == '\r')) n--;
            if (n > 0 && n < ROM_NAMELEN && !memchr(line + 4, '/', n) && line[4] != '.') { memcpy(g_last_rom, line + 4, n); g_last_rom[n] = 0; }
        } else if (!strncmp(line, "code=", 5)) {
            /* v0.2.5.1: solo se acepta si son exactamente 10 digitos */
            size_t n = strlen(line + 5), k;
            int okc;
            while (n > 0 && (line[5 + n - 1] == '\n' || line[5 + n - 1] == '\r')) n--;
            okc = (n == 10);
            for (k = 0; okc && k < n; k++) if (line[5 + k] < '0' || line[5 + k] > '9') okc = 0;
            if (okc) { memcpy(g_last_code, line + 5, 10); g_last_code[10] = 0; }
        }
    }
    fclose(f);
    logf_("opciones: pantalla=%d volumen=%d info_red=%d", g_screen, g_volume, g_netinfo);
    if (g_last_rom[0]) logf_("opciones: ultima ROM = %s", g_last_rom);
}

#ifdef NESNET_PS3

#define CB_SIZE   0x100000
#define HOST_SIZE (32 * 1024 * 1024)
#define GCM_LABEL_INDEX 255
#define LABEL_TEX0      253          /* 253 y 254: una por textura */

static gcmContextData *g_ctx;
static u32 g_dw, g_dh, g_pitch, g_off[2], g_dpitch, g_doff;
static int hr_platform_ok(void) { return g_cfg.render && g_dw >= 640 && g_dh >= 360; }   /* v0.3.0: menus a 1280x720 solo con render por CPU */
static u32 g_cur, g_first = 1, g_label = 1;
static u32 *g_cbuf[2], *g_dbuf;
static u32 *g_tex[2];
static u32  g_texoff[2];
static int  g_texsel;
static u32  g_texval[2];
static int  g_zoom = 3;
static padData g_pd[4];                  /* v0.3.5: 4 mandos (JUEGO LOCAL con adaptador) */
static uint16_t g_ui_prev;

static void gpu_wait_finish(void)
{
    rsxSetWriteBackendLabel(g_ctx, GCM_LABEL_INDEX, g_label);
    rsxFlushBuffer(g_ctx);
    {
        int guard = 0;
        while (*(vu32 *)gcmGetLabelAddress(GCM_LABEL_INDEX) != g_label) {
            usleep(30);
            if ((++guard & 0x3FF) == 0) pump();
            if (guard > 100000) { logf_("AVISO: gpu_wait_finish agotó el tiempo (3 s)"); break; }
        }
    }
    ++g_label;
}

static void gpu_wait_idle(void)
{
    rsxSetWriteBackendLabel(g_ctx, GCM_LABEL_INDEX, g_label);
    rsxSetWaitLabel(g_ctx, GCM_LABEL_INDEX, g_label);
    ++g_label;
    gpu_wait_finish();
}

static void gpu_set_target(u32 idx)
{
    gcmSurface sf;
    memset(&sf, 0, sizeof sf);
    sf.colorFormat      = GCM_SURFACE_X8R8G8B8;
    sf.colorTarget      = GCM_SURFACE_TARGET_0;
    sf.colorLocation[0] = GCM_LOCATION_RSX;
    sf.colorOffset[0]   = g_off[idx];
    sf.colorPitch[0]    = g_pitch;
    sf.colorLocation[1] = GCM_LOCATION_RSX;
    sf.colorLocation[2] = GCM_LOCATION_RSX;
    sf.colorLocation[3] = GCM_LOCATION_RSX;
    sf.colorOffset[1]   = 0;
    sf.colorOffset[2]   = 0;
    sf.colorOffset[3]   = 0;
    sf.colorPitch[1]    = 64;
    sf.colorPitch[2]    = 64;
    sf.colorPitch[3]    = 64;
    sf.depthFormat      = GCM_SURFACE_ZETA_Z16;
    sf.depthLocation    = GCM_LOCATION_RSX;
    sf.depthOffset      = g_doff;
    sf.depthPitch       = g_dpitch;
    sf.type             = GCM_SURFACE_TYPE_LINEAR;
    sf.antiAlias        = GCM_SURFACE_CENTER_1;
    sf.width            = g_dw;
    sf.height           = g_dh;
    sf.x                = 0;
    sf.y                = 0;
    rsxSetSurface(g_ctx, &sf);
}

static void gpu_init(void)
{
    videoState state;
    videoConfiguration vconfig;
    videoResolution res;
    void *host_addr = memalign(1024 * 1024, HOST_SIZE);
    int i;

    rsxInit(&g_ctx, CB_SIZE, HOST_SIZE, host_addr);

    videoGetState(0, 0, &state);
    logf_("video: modo de la TV resolucion id=%d", (int)state.displayMode.resolution);
    {
        int rid = (int)state.displayMode.resolution;
        if (g_cfg.res == 720 && rid != VIDEO_RESOLUTION_720) {
            if (videoGetResolutionAvailability(VIDEO_PRIMARY, VIDEO_RESOLUTION_720, VIDEO_ASPECT_AUTO, 0) == 1) {
                rid = VIDEO_RESOLUTION_720;
                logf_("video: forzando 720p (res=720)");
            } else logf_("AVISO: la TV no ofrece 720p, sigo con la resolucion actual");
        }
        videoGetResolution(rid, &res);
        state.displayMode.resolution = (u8)rid;
    }

    memset(&vconfig, 0, sizeof vconfig);
    vconfig.resolution = state.displayMode.resolution;
    vconfig.format     = VIDEO_BUFFER_FORMAT_XRGB;
    vconfig.pitch      = res.width * sizeof(u32);

    gpu_wait_idle();
    videoConfigure(0, &vconfig, NULL, 0);
    videoGetState(0, 0, &state);
    logf_("video: configurado %ux%u", (unsigned)res.width, (unsigned)res.height);

    gcmSetFlipMode(GCM_FLIP_VSYNC);

    g_dw = res.width;
    g_dh = res.height;
    g_pitch = g_dw * sizeof(u32);
    g_cbuf[0] = (u32 *)rsxMemalign(64, g_dh * g_pitch);
    g_cbuf[1] = (u32 *)rsxMemalign(64, g_dh * g_pitch);
    rsxAddressToOffset(g_cbuf[0], &g_off[0]);
    rsxAddressToOffset(g_cbuf[1], &g_off[1]);
    gcmSetDisplayBuffer(0, g_off[0], g_pitch, g_dw, g_dh);
    gcmSetDisplayBuffer(1, g_off[1], g_pitch, g_dw, g_dh);

    g_dpitch = g_dw * sizeof(u32);
    g_dbuf = (u32 *)rsxMemalign(64, (g_dh * g_dpitch) * 2);
    rsxAddressToOffset(g_dbuf, &g_doff);

    for (i = 0; i < 2; i++) {
        g_tex[i] = (u32 *)rsxMemalign(64, SCR_W * SCR_H * 4);
        rsxAddressToOffset(g_tex[i], &g_texoff[i]);
        memset(g_tex[i], 0, SCR_W * SCR_H * 4);
        g_texval[i] = 0;
        *(vu32 *)gcmGetLabelAddress(LABEL_TEX0 + i) = 0;
    }

    g_zoom = (int)(g_dh / SCR_H);
    if (g_cfg.render && g_zoom > 3) g_zoom = 3;      /* escribir a mano en la VRAM es lento: x3 maximo (v1.3; antes x2) */
    if (g_cfg.zoom > 0 && g_cfg.zoom < g_zoom) g_zoom = g_cfg.zoom;
    if (g_zoom < 1) g_zoom = 1;
    if (g_zoom > 4) g_zoom = 4;
    memset(g_cbuf[0], 0, g_dh * g_pitch);
    memset(g_cbuf[1], 0, g_dh * g_pitch);
    logf_("video: zoom x%d  render=%s", g_zoom, g_cfg.render ? "cpu" : "gpu");

    gpu_set_target(g_cur);
}

static void gpu_flip(void)
{
    if (!g_first) {
        int guard = 0;
        unsigned long long pf_a = now_us();
        while (gcmGetFlipStatus() != 0) {
            usleep(200);
            if ((++guard & 0xFF) == 0) pump();
            if (guard > 15000) { logf_("AVISO: el flip no termino en 3 s"); break; }
        }
        pf_wait_cur += now_us() - pf_a;
        gcmResetFlipStatus();
    } else {
        gcmResetFlipStatus();
    }
    gcmSetFlip(g_ctx, g_cur);
    rsxFlushBuffer(g_ctx);
    gcmSetWaitFlip(g_ctx);
    g_cur ^= 1;
    gpu_set_target(g_cur);
    g_first = 0;
}

static void gpu_blit_canvas(void)
{
    gcmTransferScale scale;
    gcmTransferSurface surface;
    int sel = g_texsel;
    float zoom = (float)g_zoom;

    if (g_cfg.render) {
        /* Modo CPU: sin transferencia ni clear ni blend de la GPU; escribo directo en el buffer de pantalla */
        static unsigned cpu_frame[2];     /* un contador por buffer de pantalla (v1.4) */
        if (!g_first) {
            int guard = 0;
            unsigned long long pf_a = now_us();
            while (gcmGetFlipStatus() != 0 && guard++ < 15000) usleep(200);
            pf_wait_cur += now_us() - pf_a;
        }
        g_stage = "cpu-copia";
        /* v1.3: cada 4 cuadros DE CADA BUFFER se limpia lo que queda fuera del juego (bordes) para que no se quede el
         * residuo del XMB (reloj / bateria del mando); el juego mismo se repinta siempre.
         * v1.8.2: el escalado (modo de pantalla elegido en OPCIONES) y esa limpieza viven en canvas_blit_cpu. */
        if (g_hr_on) {                      /* v0.3.0: pantalla de menu a 1280x720 */
            hr_blit_display((uint32_t *)g_cbuf[g_cur], (int)g_dw, (int)g_dh);
            g_hr_on = 0;
            cpu_frame[0] = cpu_frame[1] = 0;   /* el primer cuadro de juego despues limpia los bordes */
            return;
        }
        canvas_blit_cpu((uint32_t *)g_cbuf[g_cur], (int)g_dw, (int)g_dh, g_ingame ? g_screen : MENU_SCREEN, g_zoom, (const uint32_t *)g_fb, &cpu_frame[g_cur & 1]);
        return;
    }

    g_texsel ^= 1;

    /* Esperar a que la GPU termine de leer ESTA textura (la uso cada 2 cuadros) antes de
     * escribirla otra vez; con tope de ~0,5 s para no quedarse esperando para siempre. */
    g_stage = "gpu-espera-textura";
    {
        int guard = 0;
        while (*(vu32 *)gcmGetLabelAddress(LABEL_TEX0 + sel) != g_texval[sel] && guard++ < 16000)
            usleep(30);
        if (guard >= 16000) logf_("AVISO: la GPU no libero la textura %d a tiempo", sel);
    }
    g_stage = "gpu-copia-textura";
    memcpy(g_tex[sel], g_fb, SCR_W * SCR_H * 4);

    rsxSetClearColor(g_ctx, 0x00000000);
    rsxSetClearDepthStencil(g_ctx, 0xffff);
    rsxClearSurface(g_ctx, GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A |
                           GCM_CLEAR_S | GCM_CLEAR_Z);

    rsxSetBlendFunc(g_ctx, GCM_SRC_ALPHA, GCM_ONE_MINUS_SRC_ALPHA,
                    GCM_SRC_ALPHA, GCM_ONE_MINUS_SRC_ALPHA);
    rsxSetBlendEquation(g_ctx, GCM_FUNC_ADD, GCM_FUNC_ADD);
    rsxSetBlendEnable(g_ctx, GCM_TRUE);

    memset(&scale, 0, sizeof scale);
    scale.conversion = GCM_TRANSFER_CONVERSION_TRUNCATE;
    scale.format     = GCM_TRANSFER_SCALE_FORMAT_A8R8G8B8;
    scale.origin     = GCM_TRANSFER_ORIGIN_CORNER;
    scale.operation  = GCM_TRANSFER_OPERATION_SRCCOPY_AND;
    scale.interp     = GCM_TRANSFER_INTERPOLATOR_NEAREST;
    scale.clipX = 0;
    scale.clipY = 0;
    scale.clipW = g_dw;
    scale.clipH = g_dh;
    scale.outX  = (g_dw - SCR_W * g_zoom) / 2;
    scale.outY  = (g_dh - SCR_H * g_zoom) / 2;
    scale.outW  = SCR_W * g_zoom;
    scale.outH  = SCR_H * g_zoom;
    scale.ratioX = rsxGetFixedSint32(1.f / zoom);
    scale.ratioY = rsxGetFixedSint32(1.f / zoom);
    scale.inX = rsxGetFixedUint16(0);
    scale.inY = rsxGetFixedUint16(0);
    scale.inW = SCR_W;
    scale.inH = SCR_H;
    scale.offset = g_texoff[sel];
    scale.pitch  = sizeof(u32) * SCR_W;

    surface.format = GCM_TRANSFER_SURFACE_FORMAT_A8R8G8B8;
    surface.pitch  = g_pitch;
    surface.offset = g_off[g_cur];

    g_stage = "gpu-encolar-blit";
    rsxSetTransferScaleMode(g_ctx, GCM_TRANSFER_LOCAL_TO_LOCAL, GCM_TRANSFER_SURFACE);
    rsxSetTransferScaleSurface(g_ctx, &scale, &surface);

    /* la GPU escribe esta marca cuando termine el blit de esta textura */
    g_texval[sel]++;
    rsxSetWriteBackendLabel(g_ctx, LABEL_TEX0 + sel, g_texval[sel]);
}

static void present(void)
{
    unsigned long long pf_a = now_us();
    gpu_blit_canvas();
    g_stage = "gpu-flip";
    gpu_flip();
    g_stage = "ok";
    heartbeat();
    pf_draw_cur += now_us() - pf_a;       /* incluye la espera del vsync; pf_frame_end la descuenta */
}

static void sysutil_cb(u64 status, u64 param, void *usrdata)
{
    (void)param; (void)usrdata;
    if (status == SYSUTIL_EXIT_GAME) g_running = 0;
}

static void pump(void) { sysUtilCheckCallback(); au_pump(); }

static void exit_cb(void)
{
    static int done;
    if (done) return;
    done = 1;
    sysUtilUnregisterCallback(SYSUTIL_EVENT_SLOT0);
    au_close();
    if (g_ctx) { gcmSetWaitFlip(g_ctx); rsxFinish(g_ctx, 1); }
}

static void platform_init(void)
{
    gpu_init();
    atexit(exit_cb);
    sysUtilRegisterCallback(0, sysutil_cb, NULL);
}

static void net_ensure(void)
{
    static int ready;
    if (!ready) { logf_("iniciando red"); netInitialize(); ready = 1; logf_("red lista"); }
}

/* Lee el mando 'port'; conserva el ultimo estado si no hay cambios */
static padData *pad_read(int port)
{
    padInfo pi;
    padData d;
    ioPadGetInfo(&pi);
    /* v1.9: un mando apagado/desconectado (o sin lectura todavia) debe quedar con las palancas en el CENTRO (128).
     * Con 0 la palanca parecia empujada a la izquierda/arriba y el jugador 2 se movia solo (error de la v1.8.1 en adelante). */
    if (!pi.status[port]) { memset(&g_pd[port], 0, sizeof g_pd[port]); g_pd[port].ANA_L_H = g_pd[port].ANA_L_V = g_pd[port].ANA_R_H = g_pd[port].ANA_R_V = 128; return &g_pd[port]; }
    memset(&d, 0, sizeof d);
    ioPadGetData(port, &d);
    if (d.len > 0) g_pd[port] = d;
    else if (!g_pd[port].ANA_L_H && !g_pd[port].ANA_L_V) g_pd[port].ANA_L_H = g_pd[port].ANA_L_V = g_pd[port].ANA_R_H = g_pd[port].ANA_R_V = 128;   /* aun sin lectura valida */
    return &g_pd[port];
}

/* v1.8.2: botones de la PS3 apretados, como mascara PB_BIT (los que se pueden asignar en OPCIONES) */
static uint32_t pad_buttons(const padData *d)
{
    uint32_t m = 0;
    if (d->BTN_CROSS)    m |= PB_BIT(PB_CROSS);
    if (d->BTN_CIRCLE)   m |= PB_BIT(PB_CIRCLE);
    if (d->BTN_SQUARE)   m |= PB_BIT(PB_SQUARE);
    if (d->BTN_TRIANGLE) m |= PB_BIT(PB_TRIANGLE);
    if (d->BTN_L1)       m |= PB_BIT(PB_L1);
    if (d->BTN_R1)       m |= PB_BIT(PB_R1);
    if (d->BTN_L2)       m |= PB_BIT(PB_L2);
    if (d->BTN_R2)       m |= PB_BIT(PB_R2);
    if (d->BTN_L3)       m |= PB_BIT(PB_L3);
    if (d->BTN_R3)       m |= PB_BIT(PB_R3);
    if (d->BTN_START)    m |= PB_BIT(PB_START);
    if (d->BTN_SELECT)   m |= PB_BIT(PB_SELECT);
    return m;
}

static uint16_t pad_nes_bits(int port)
{
    padData *d = pad_read(port);
    uint16_t dirs = 0;
    if (d->BTN_UP)     dirs |= NB_UP;
    if (d->BTN_DOWN)   dirs |= NB_DOWN;
    if (d->BTN_LEFT)   dirs |= NB_LEFT;
    if (d->BTN_RIGHT)  dirs |= NB_RIGHT;
    dirs |= stick_nes_bits(d->ANA_L_H, d->ANA_L_V);       /* palanca izquierda = cruz */
    return snes_bits(pad_buttons(d), dirs, port);
}

static uint16_t ui_edges(void)
{
    padData *d = pad_read(0);
    uint16_t c = 0, e;
    if (d->BTN_UP)     c |= UI_UP;
    if (d->BTN_DOWN)   c |= UI_DOWN;
    if (d->BTN_LEFT)   c |= UI_LEFT;
    if (d->BTN_RIGHT)  c |= UI_RIGHT;
    {   /* v1.8.1: palanca izquierda tambien mueve los menus */
        uint16_t sb = stick_nes_bits(d->ANA_L_H, d->ANA_L_V);
        if (sb & NB_UP)    c |= UI_UP;
        if (sb & NB_DOWN)  c |= UI_DOWN;
        if (sb & NB_LEFT)  c |= UI_LEFT;
        if (sb & NB_RIGHT) c |= UI_RIGHT;
    }
    if (d->BTN_CROSS)  c |= UI_OK;
    if (d->BTN_CIRCLE) c |= UI_CANCEL;
    if (d->BTN_START)  c |= UI_START;
    if (d->BTN_SQUARE) c |= UI_SQUARE;
    if (d->BTN_TRIANGLE) c |= UI_TRI;
    if (d->BTN_R1) c |= UI_R1;
    e = c & ~g_ui_prev;
    g_ui_prev = c;
    return e;
}

/* v0.2.9: R3 (clic de la palanca izquierda) abre el menu en partida (antes R2: un dedo que se escapaba abria el menu y frenaba la
 * partida online). prime=1 solo memoriza el estado actual, para ignorar un R3 que siga apretado al empezar la partida. */
static int exit_pressed(int prime, uint32_t frame)
{
    static int prev;
    padData *d = pad_read(0);
    int now = d->BTN_R3 ? 1 : 0;
    int e = now && !prev;
    (void)frame;
    prev = now;
    return prime ? 0 : e;
}

/* v0.3.5: L2 del mando 1 = captura de pantalla (solo en partida). prime=1 solo memoriza el estado actual. */
static int shot_pressed(int prime, uint32_t frame)
{
    static int prev;
    padData *d = pad_read(0);
    int now = d->BTN_L2 ? 1 : 0;
    int e = now && !prev;
    (void)frame;
    prev = now;
    return prime ? 0 : e;
}

/* medidas reales de la pantalla (la captura sale del mismo tamano que la imagen del juego) */
static void shot_geometry(int *dw, int *dh, int *z) { *dw = (int)g_dw; *dh = (int)g_dh; *z = g_zoom; }

/* descarta pulsaciones viejas del menu (memoriza lo que esta apretado ahora) */
static void ui_prime(void) { (void)ui_edges(); }

#else /* ------------------------- version de pruebas (PC) ------------- */

static int hr_platform_ok(void) { return getenv("NESNET_NOHR") == NULL; }   /* v0.3.0 (pruebas): NESNET_NOHR=1 usa el dibujo viejo */
static void pump(void) {}
static void present(void);                 /* definida mas abajo (puede volcar capturas de pantalla) */
static void net_ensure(void) {}

/* Pulsaciones simuladas del menu: u d l r = direcciones, x = OK, o = cancelar, s = START.
 * Al agotarse el guion (si habia uno) la app se cierra, para que las pruebas terminen solas. */
static const char *g_ui_script = "";
static int g_ui_has_script;
static uint32_t g_exit_at = 0xFFFFFFFEu;   /* prueba: frame en el que "se aprieta R2" (NESNET_R2) */
static uint32_t g_exit_at2 = 0xFFFFFFFEu;  /* prueba v1.9.1: segundo R2 (NESNET_R2B) */
static uint16_t ui_edges(void)
{
    char c = *g_ui_script;
    if (!c) { if (g_ui_has_script) g_running = 0; return 0; }
    g_ui_script++;
    switch (c) {
    case 'u': return UI_UP;
    case 'd': return UI_DOWN;
    case 'l': return UI_LEFT;
    case 'r': return UI_RIGHT;
    case 'x': return UI_OK;
    case 'o': return UI_CANCEL;
    case 's': return UI_START;
    case 'q': return UI_SQUARE;
    case 't': return UI_TRI;
    case 'm': return UI_R1;
    default:  return 0;
    }
}
static uint16_t pad_nes_bits(int port) { (void)port; return 0; }
static void ui_prime(void) {}
static int exit_pressed(int prime, uint32_t frame) { return !prime && (frame == g_exit_at || frame == g_exit_at2); }
/* prueba v0.3.5: "se aprieta L2" en los cuadros de NESNET_SHOTF=a,b,c (hasta 8) */
static uint32_t g_shot_at[8] = { NO_FRAME, NO_FRAME, NO_FRAME, NO_FRAME, NO_FRAME, NO_FRAME, NO_FRAME, NO_FRAME };
static int shot_pressed(int prime, uint32_t frame)
{
    int k;
    if (prime) return 0;
    for (k = 0; k < 8; k++) if (frame == g_shot_at[k]) return 1;
    return 0;
}
static void shot_geometry(int *dw, int *dh, int *z)
{
    const char *e = getenv("NESNET_SHOTGEOM");             /* prueba: "ancho,alto,zoom" */
    *dw = 1280; *dh = 720; *z = 3;
    if (e && strchr(e, ',')) { *dw = atoi(e); *dh = atoi(strchr(e, ',') + 1); if (strchr(strchr(e, ',') + 1, ',')) *z = atoi(strrchr(e, ',') + 1); }
}

/* Capturas de prueba: NESNET_SHOTDIR=carpeta NESNET_SHOTS=3,40,90 (numeros de present()) */
static void dump_ppm(const char *path);
static uint32_t g_present_n;
static unsigned long long g_fake_draw_us;      /* prueba v0.2.5: NESNET_FAKEDRAW_MS = costo simulado del dibujo */
static void present(void)
{
    const char *dir = getenv("NESNET_SHOTDIR"), *lst = getenv("NESNET_SHOTS");
    if (g_fake_draw_us) { unsigned long long t0 = now_us(); while (now_us() - t0 < g_fake_draw_us) {} pf_draw_cur += now_us() - t0; }
    heartbeat();
    g_present_n++;
    if (dir && lst) {
        const char *p = lst;
        while (*p) {
            if ((uint32_t)atoi(p) == g_present_n) {
                char path[400];
                snprintf(path, sizeof path, "%s/shot_%u.ppm", dir, (unsigned)g_present_n);
                dump_ppm(path);
            }
            while (*p && *p != ',') p++;
            if (*p == ',') p++;
        }
    }
    g_hr_on = 0;
}

/* Mando simulado: determinista por (jugador, frame); cambia cada 6 frames */
static uint16_t script_input(int slot, uint32_t f)
{
    uint32_t x = (f / 6 + 1) * 2654435761u ^ ((uint32_t)(slot + 1) * 40503u * 2246822519u);
    uint16_t b;
    x ^= x >> 15; x *= 2246822519u; x ^= x >> 13; x *= 3266489917u; x ^= x >> 16;
    b = (uint16_t)(x & 0xFFF);            /* 12 botones SNES */
    if ((b & NB_UP) && (b & NB_DOWN))   b &= ~NB_DOWN;
    if ((b & NB_LEFT) && (b & NB_RIGHT)) b &= ~NB_RIGHT;
    return b;
}
#endif

/* ------------------------------------------------------------------ */
/* Nucleo libretro (FCEUmm)                                            */
/* ------------------------------------------------------------------ */
static bool env_cb(unsigned cmd, void *data)
{
    switch (cmd) {
    case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: {
        enum retro_pixel_format f = *(enum retro_pixel_format *)data;
        if (f == RETRO_PIXEL_FORMAT_RGB565 || f == RETRO_PIXEL_FORMAT_XRGB8888) {
            g_pixfmt = (unsigned)f;
            return true;
        }
        return false;
    }
    case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
    case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
        *(const char **)data = g_dir;
        return true;
    case RETRO_ENVIRONMENT_GET_CAN_DUPE:
        *(bool *)data = true;
        return true;
    case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS:
        return true;          /* Genesis Plus GX pide la entrada como RETRO_DEVICE_ID_JOYPAD_MASK */
    default:
        return false;
    }
}

static void video_cb(const void *data, unsigned w, unsigned h, size_t pitch)
{
    unsigned x, y, ox, oy, sx = 1, sy = 1, ow, oh;
    uint32_t hsh = 2166136261u;
    unsigned long long pf_a, pf_b;
    if (!data) return;                      /* frame repetido: no hay cambios */
    g_vid_fresh = 1;
    pf_a = now_us();
    if (w >= 400) sx = 2;                   /* alta resolucion (512 columnas): se toma 1 de cada 2 */
    if (h >= 400) sy = 2;                   /* entrelazado (448 lineas): se toma 1 de cada 2 */
    ow = w / sx; oh = h / sy;
    if (ow > SCR_W) ow = SCR_W;
    if (oh > SCR_H) oh = SCR_H;
    ox = (SCR_W - ow) / 2;
    oy = (SCR_H - oh) / 2;
    for (y = 0; y < SCR_W * SCR_H; y++) g_fb[y] = 0xFF000000;
    g_vx = (int)ox; g_vy = (int)oy; g_vw = (int)ow; g_vh = (int)oh;
    for (y = 0; y < oh; y++) {
        const uint8_t *row = (const uint8_t *)data + (size_t)(y * sy) * pitch;
        uint32_t *dst = &g_fb[(oy + y) * SCR_W + ox];
        for (x = 0; x < ow; x++) {
            uint32_t px;
            if (g_pixfmt == RETRO_PIXEL_FORMAT_RGB565) {
                uint32_t p = ((const uint16_t *)row)[x * sx];
                uint32_t r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
                px = 0xFF000000u | (((r << 3) | (r >> 2)) << 16) |
                     (((g << 2) | (g >> 4)) << 8) | ((b << 3) | (b >> 2));
            } else {
                px = 0xFF000000u | (((const uint32_t *)row)[x * sx] & 0x00FFFFFFu);
            }
            dst[x] = px;
        }
    }
    pf_b = now_us();
    if (g_hash_on && g_hash_now) {
        /* v0.3.3: huella rapida: la imagen completa, un pixel entero por paso (antes 4 pasos por pixel) y en 4 carriles
         * independientes para que el procesador no espere cada multiplicacion. Cuesta unas 4-8 veces menos que la de antes. */
        uint32_t h0 = hsh, h1 = 0x9E3779B9u, h2 = 0x85EBCA6Bu, h3 = 0xC2B2AE35u;
        const uint32_t *fp = g_fb;
        for (y = 0; y < SCR_W * SCR_H; y += 4) {
            h0 = (h0 ^ fp[y])     * 16777619u;
            h1 = (h1 ^ fp[y + 1]) * 16777619u;
            h2 = (h2 ^ fp[y + 2]) * 16777619u;
            h3 = (h3 ^ fp[y + 3]) * 16777619u;
        }
        g_frame_crc = fnv_u32(fnv_u32(fnv_u32(h0, h1), h2), h3);
    }
    pf_vcb_cur  += pf_b - pf_a;
    pf_hash_cur += now_us() - pf_b;
}

static void audio_cb(int16_t l, int16_t r) { int16_t s2[2]; s2[0] = l; s2[1] = r; au_push(s2, 1); }
static size_t audio_batch_cb(const int16_t *d, size_t frames) { au_push(d, frames); return frames; }
static void input_poll_cb(void) {}
static int16_t input_state_cb(unsigned port, unsigned dev, unsigned idx, unsigned id)
{
    (void)idx;
    if (port > 4u || dev != RETRO_DEVICE_JOYPAD) return 0;
    if (id == RETRO_DEVICE_ID_JOYPAD_MASK) return (int16_t)(g_pad[port] & 0x0FFF);
    if (id > 11) return 0;
    return (int16_t)((g_pad[port] >> id) & 1);
}

static int read_whole_file(const char *path, uint8_t **buf, size_t *size)
{
    FILE *f = fopen(path, "rb");
    long n;
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return 0; }
    *buf = (uint8_t *)malloc((size_t)n);
    if (!*buf || fread(*buf, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(*buf); *buf = NULL; return 0; }
    fclose(f);
    *size = (size_t)n;
    return 1;
}

static int hr_inflate_raw(const uint8_t *src, size_t n, uint8_t *out, size_t cap, size_t *outn);   /* definido mas abajo (lector de PNG) */

/* ---- v0.3.2: ROMs dentro de un .zip (igual que Katari v0.2.1). Se usa la primera entrada .sfc / .smc / .swc / .fig
 * (sin cifrar, guardada o deflate). El CRC con el que se emparejan las dos consolas es el de la ROM de dentro, asi que un
 * .zip y la misma ROM suelta se reconocen como el mismo juego (y comparten saves y estados). ---- */
#define ZIP_MAX_FILE  (9u * 1024u * 1024u)
#define ZIP_MAX_ROM   (8u * 1024u * 1024u + 512u)
static uint32_t zp_u16(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
static uint32_t zp_u32(const uint8_t *p) { return zp_u16(p) | (zp_u16(p + 2) << 16); }
static int zp_rom_ext(const char *n, size_t len)
{
    char e[4];
    int i;
    if (len < 4 || n[len - 3] != '.') {
        if (len < 5 || n[len - 4] != '.') return 0;
        for (i = 0; i < 3; i++) e[i] = (char)tolower((unsigned char)n[len - 3 + i]);
        e[3] = 0;
        return !strcmp(e, "bin") || !strcmp(e, "gen") || !strcmp(e, "smd") || !strcmp(e, "sms");
    }
    e[0] = (char)tolower((unsigned char)n[len - 2]); e[1] = (char)tolower((unsigned char)n[len - 1]); e[2] = 0;
    return !strcmp(e, "md") || !strcmp(e, "gg") || !strcmp(e, "sg");
}
/* busca la entrada de la ROM; devuelve 1 y deja la posicion de sus datos, tamanos, metodo y CRC32 */
static int zip_find(const uint8_t *z, size_t n, size_t *dpos, size_t *csize, size_t *usize, int *method, uint32_t *crc, char *inner, size_t icap)
{
    size_t i, lo, cdo, p;
    uint32_t cnt, k;
    if (n < 22) return 0;
    lo = n > 65557 ? n - 65557 : 0;
    for (i = n - 22 + 1; i-- > lo; ) if (zp_u32(z + i) == 0x06054b50u) break;
    if (i + 1 == lo || zp_u32(z + i) != 0x06054b50u) return 0;
    cnt = zp_u16(z + i + 10); cdo = zp_u32(z + i + 16);
    p = cdo;
    for (k = 0; k < cnt; k++) {
        uint32_t flags, meth, comp, unc, nl, el, cl, lho, c32;
        size_t ldn, lde;
        if (p + 46 > n || zp_u32(z + p) != 0x02014b50u) return 0;
        flags = zp_u16(z + p + 8); meth = zp_u16(z + p + 10); c32 = zp_u32(z + p + 16);
        comp = zp_u32(z + p + 20); unc = zp_u32(z + p + 24);
        nl = zp_u16(z + p + 28); el = zp_u16(z + p + 30); cl = zp_u16(z + p + 32); lho = zp_u32(z + p + 42);
        if (p + 46 + nl > n) return 0;
        if (!(flags & 1) && (meth == 0 || meth == 8) && unc >= 32u * 1024u && unc <= ZIP_MAX_ROM &&
            zp_rom_ext((const char *)z + p + 46, nl) && (!inner || nl < icap)) {
            if ((size_t)lho + 30 > n || zp_u32(z + lho) != 0x04034b50u) return 0;
            ldn = zp_u16(z + lho + 26); lde = zp_u16(z + lho + 28);
            *dpos = (size_t)lho + 30 + ldn + lde;
            if (*dpos > n || comp > n - *dpos) return 0;
            *csize = comp; *usize = unc; *method = (int)meth; *crc = c32;
            if (inner) {
                const char *nm = (const char *)z + p + 46;
                size_t b = nl;
                while (b > 0 && nm[b - 1] != '/' && nm[b - 1] != '\\') b--;
                memcpy(inner, nm + b, nl - b); inner[nl - b] = 0;
            }
            return 1;
        }
        p += 46 + nl + el + cl;
    }
    return 0;
}
static int path_is_zip(const char *path)
{
    size_t n = strlen(path);
    return n > 4 && path[n - 4] == '.' && tolower((unsigned char)path[n - 3]) == 'z' && tolower((unsigned char)path[n - 2]) == 'i' && tolower((unsigned char)path[n - 1]) == 'p';
}
/* lee una ROM: archivo normal o la ROM de dentro de un .zip. inner (opcional) recibe el nombre del archivo de dentro. */
static int read_rom_file(const char *path, uint8_t **buf, size_t *size, char *inner, size_t icap)
{
    uint8_t *z = NULL, *out;
    size_t zn = 0, dpos, cs, us, got = 0;
    int meth, ok = 0;
    uint32_t c32;
    char nm[300];
    if (inner && icap) inner[0] = 0;
    if (!path_is_zip(path)) return read_whole_file(path, buf, size);
    if (!read_whole_file(path, &z, &zn)) return 0;
    if (zn > ZIP_MAX_FILE || !zip_find(z, zn, &dpos, &cs, &us, &meth, &c32, nm, sizeof nm)) { free(z); logf_("zip: %s no trae una ROM de Sega valida", path); return 0; }
    out = (uint8_t *)malloc(us);
    if (out) {
        if (meth == 0) { if (cs == us) { memcpy(out, z + dpos, us); ok = 1; } }
        else ok = hr_inflate_raw(z + dpos, cs, out, us, &got) && got == us;
        if (ok && crc32_buf(out, us) != c32) { ok = 0; logf_("zip: CRC de %s no coincide (zip danado)", nm); }
    }
    free(z);
    if (!ok) { free(out); logf_("zip: no pude descomprimir %s", path); return 0; }
    *buf = out; *size = us;
    if (inner && icap) snprintf(inner, icap, "%s", nm);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Selector de ROMs (v1.7): USRDIR/roms/, reconocidas por su cabecera  */
/* ------------------------------------------------------------------ */
typedef struct { char name[ROM_NAMELEN]; uint32_t size; uint32_t crc; int has_crc; int sys; int sys_sure; } RomEnt;   /* v1.9: tamano y CRC32 (el CRC se calcula al detenerse el cursor) */
static RomEnt g_roms[ROM_MAX];
static int    g_nroms;

static int name_cmp(const char *a, const char *b)
{
    for (;; a++, b++) {
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'a' && x <= 'z') x -= 32;
        if (y >= 'a' && y <= 'z') y -= 32;
        if (x != y) return x < y ? -1 : 1;
        if (!x) return 0;
    }
}

static int rom_cmp(const void *a, const void *b)
{
    return name_cmp(((const RomEnt *)a)->name, ((const RomEnt *)b)->name);
}

/* 1 si el archivo parece una ROM de SNES: archivo normal, tamano razonable y extension .md/.bin/.gen/.smd/.sms/.gg/.sg */
static int is_snes_file(const char *path)
{
    struct stat st;
    const char *dot = strrchr(path, '.');
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return 0;
    if (path_is_zip(path)) return st.st_size >= 100 && (unsigned long long)st.st_size <= ZIP_MAX_FILE;   /* v0.3.2: .zip con una ROM dentro */
    if (st.st_size < 8 * 1024 || st.st_size > 8 * 1024 * 1024 + 512) return 0;
    if (!dot) return 0;
    return !name_cmp(dot, ".MD") || !name_cmp(dot, ".BIN") || !name_cmp(dot, ".GEN") || !name_cmp(dot, ".SMD") ||
           !name_cmp(dot, ".SMS") || !name_cmp(dot, ".GG") || !name_cmp(dot, ".SG");
}

/* v0.3.3: consola de una ROM: 1 MD, 2 SMS, 3 GG, 4 SG. Primero por la cabecera; si no hay, por la extension (la de dentro si es .zip) */
static int sega_ext_sys(const char *n)
{
    const char *d = strrchr(n, '.');
    if (!d) return 1;
    if (!name_cmp(d, ".GG")) return 3;
    if (!name_cmp(d, ".SMS")) return 2;
    if (!name_cmp(d, ".SG")) return 4;
    return 1;
}
/* devuelve 1 si la cabecera lo confirma */
static int sega_detect(const uint8_t *b, size_t n, const char *hint, int *sys)
{
    static const size_t hs[3] = { 0x7FF0, 0x3FF0, 0x1FF0 };
    int i;
    if (n >= 0x104 && (!memcmp(b + 0x100, "SEGA", 4) || (b[0x100] == ' ' && !memcmp(b + 0x101, "SEGA", 4)))) { *sys = 1; return 1; }
    for (i = 0; i < 3; i++)
        if (n >= hs[i] + 16 && !memcmp(b + hs[i], "TMR SEGA", 8)) {
            int r = b[hs[i] + 15] >> 4;
            if (r == 5 || r == 6 || r == 7) { *sys = 3; return 1; }
            if (r == 3 || r == 4) { *sys = 2; return 1; }
        }
    *sys = sega_ext_sys(hint);
    return 0;
}

static void roms_scan(void)
{
    char dir[300], path[420];
    DIR *d;
    struct dirent *e;
    g_nroms = 0;
    snprintf(dir, sizeof dir, "%s/roms", g_dir);
    mkdir(dir, 0777);                    /* si no existe, la crea para que se sepa donde van las ROMs */
    { char cdir[420]; snprintf(cdir, sizeof cdir, "%s/covers", g_dir); mkdir(cdir, 0777); }   /* v0.3.1: tambien la de caratulas */
    d = opendir(dir);
    if (!d) { logf_("roms: no pude abrir %s (errno=%d)", dir, errno); return; }
    while ((e = readdir(d)) != NULL && g_nroms < ROM_MAX) {
        if (e->d_name[0] == '.') continue;
        if (strlen(e->d_name) >= ROM_NAMELEN) { logf_("roms: nombre demasiado largo, lo salto"); continue; }
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (!is_snes_file(path)) continue;
        snprintf(g_roms[g_nroms].name, ROM_NAMELEN, "%s", e->d_name);
        {
            struct stat st;
            g_roms[g_nroms].size = stat(path, &st) == 0 ? (uint32_t)st.st_size : 0;
            g_roms[g_nroms].crc = 0;
            g_roms[g_nroms].has_crc = 0;
            g_roms[g_nroms].sys = sega_ext_sys(e->d_name);
            g_roms[g_nroms].sys_sure = 0;
            if (!path_is_zip(path)) {
                FILE *hf = fopen(path, "rb");
                if (hf) {
                    static uint8_t hb[0x8010];
                    size_t hn = fread(hb, 1, sizeof hb, hf);
                    fclose(hf);
                    g_roms[g_nroms].sys_sure = sega_detect(hb, hn, e->d_name, &g_roms[g_nroms].sys);
                }
            }
            if (path_is_zip(path)) {              /* v0.3.2: el tamano que se muestra es el de la ROM de dentro */
                uint8_t *zb = NULL;
                size_t zn = 0, dp, cs, us;
                int me, okz = 0;
                uint32_t c32;
                if (read_whole_file(path, &zb, &zn)) {
                    { char inn[260]; inn[0] = 0;
                      if (zip_find(zb, zn, &dp, &cs, &us, &me, &c32, inn, sizeof inn)) { g_roms[g_nroms].size = (uint32_t)us; okz = 1; g_roms[g_nroms].sys = sega_ext_sys(inn); } }
                    free(zb);
                }
                if (!okz) { logf_("roms: %s no trae una ROM de Sega dentro: no se lista", e->d_name); continue; }
            }
        }
        g_nroms++;
    }
    closedir(d);
    if (g_nroms > 1) qsort(g_roms, (size_t)g_nroms, sizeof g_roms[0], rom_cmp);
    logf_("roms: %d ROM(s) en %s", g_nroms, dir);
}

/* Algunas ROMs traen 512 bytes de cabecera de copiador al inicio (tamano = multiplo de 1024 + 512). Para comparar la ROM
 * entre las dos consolas se calcula el CRC32 SIN esa cabecera: asi un .smc con cabecera y el mismo juego en .sfc sin ella
 * se reconocen como la misma ROM. */
static uint32_t snes_crc(const uint8_t *d, size_t n)
{
    return crc32_buf(d, n);          /* Sega: el CRC de toda la ROM (el nucleo ya sabe leer .smd) */
}

/* 1 si la cabecera dice que el cartucho trae el chip Super FX (GSU). Se miran las dos posiciones habituales de la cabecera
 * (LoROM $7FC0, HiROM $FFC0) y solo se acepta si el checksum de la cabecera es coherente (complemento + suma = $FFFF). */
static int snes_is_superfx(const uint8_t *d, size_t n)
{
    size_t off = 0, bases[2] = { 0x7FC0u, 0xFFC0u }, k;
    (void)d; (void)n; (void)off; (void)bases; (void)k;
    return 0;
    for (k = 0; k < 2; k++) {
        size_t b = off + bases[k];
        unsigned chip, comp, sum;
        if (n < b + 0x20) continue;
        comp = d[b + 0x1C] | ((unsigned)d[b + 0x1D] << 8);
        sum  = d[b + 0x1E] | ((unsigned)d[b + 0x1F] << 8);
        if ((comp ^ sum) != 0xFFFFu) continue;
        chip = d[b + 0x16];
        if ((chip >> 4) == 1 && (chip & 0x0Fu) >= 3) return 1;
    }
    return 0;
}

/* Adaptador de 4 mandos por defecto, segun el campo de mandos de la cabecera del Mega Drive (offset 0x190):
 * 'O' = J-Cart (sin adaptador), '4' = Team Player; si no, 4-Way Play (los juegos de EA). El host lo puede cambiar con triangulo. */
static int sega_adapter_default(const uint8_t *d, size_t n)
{
    size_t i;
    int jc = 0, tp = 0;
    if (n >= 0x1A0 && !memcmp(d + 0x100, "SEGA", 4)) {
        for (i = 0x190; i < 0x1A0; i++) { if (d[i] == 'O') jc = 1; if (d[i] == '4') tp = 1; }
    }
    return jc ? ADP_AUTO : tp ? ADP_TEAM : ADP_WAY;
}

/* Lee la ROM g_roms[idx] y la deja como la activa (g_rom/g_romcrc). 1 = bien */
static int rom_load(int idx)
{
    char path[420];
    uint8_t *buf = NULL;
    size_t sz = 0;
    char inner[300];
    g_rom_why = "";
    snprintf(path, sizeof path, "%s/roms/%s", g_dir, g_roms[idx].name);
    if (!read_rom_file(path, &buf, &sz, inner, sizeof inner)) { logf_("roms: no pude leer %s", path); if (path_is_zip(path)) g_rom_why = "NO PUDE ABRIR EL .ZIP"; return 0; }
    if (snes_is_superfx(buf, sz))           /* v0.3.4: el Super FX ya se acepta (el nucleo Snes9x 2010 lo emula); solo se anota */
        logf_("roms: %s trae el chip Super FX (activado desde la v0.3.4)", g_roms[idx].name);
    free(g_rom);
    g_rom = buf;
    g_romsz = sz;
    g_romcrc = snes_crc(g_rom, g_romsz);
    g_adapter = sega_adapter_default(g_rom, g_romsz);
    if (inner[0]) { snprintf(g_cfg.rom, sizeof g_cfg.rom, "%s/roms/%s", g_dir, inner); logf_("roms: ROM dentro del zip: %s", inner); }
    else snprintf(g_cfg.rom, sizeof g_cfg.rom, "%s", path);
    snprintf(g_rom_name, sizeof g_rom_name, "%s", g_roms[idx].name);
    logf_("ROM elegida: %s  %u bytes  crc32=%08X", g_rom_name, (unsigned)g_romsz, (unsigned)g_romcrc);
    return 1;
}

static void core_boot(void)
{
    retro_set_environment(env_cb);
    retro_set_video_refresh(video_cb);
    retro_set_audio_sample(audio_cb);
    retro_set_audio_sample_batch(audio_batch_cb);
    retro_set_input_poll(input_poll_cb);
    retro_set_input_state(input_state_cb);
    retro_init();
}


static void core_log_av(void)
{
    struct retro_system_av_info av;
    memset(&av, 0, sizeof av);
    retro_get_system_av_info(&av);
    if (av.timing.sample_rate >= 8000.0 && av.timing.sample_rate <= 96000.0) g_au_inrate = av.timing.sample_rate;
    logf_("audio: el nucleo entrega %d Hz a %d cuadros/s", (int)g_au_inrate, (int)(av.timing.fps + 0.5));
}

/* SOLO: dos mandos normales (puertos 1 y 2) */
/* Genesis Plus GX lee la ROM siempre desde un ARCHIVO (no usa los bytes que se le pasan). Si la ROM es un archivo normal se
 * usa tal cual; si viene de un .zip se escribe una copia temporal USRDIR/rom_tmp.<ext> con la extension de la ROM de dentro. */
static char g_core_path[460];
static const char *core_rom_path(void)
{
    FILE *f = fopen(g_cfg.rom, "rb");
    const char *dot = strrchr(g_cfg.rom, '.'), *sl = strrchr(g_cfg.rom, '/');
    if (f) { fclose(f); return g_cfg.rom; }
    snprintf(g_core_path, sizeof g_core_path, "%s/rom_tmp%s", g_dir, (dot && (!sl || dot > sl) && strlen(dot) < 6) ? dot : ".md");
    f = fopen(g_core_path, "wb");
    if (!f) { logf_("AVISO: no pude escribir %s", g_core_path); return g_cfg.rom; }
    fwrite(g_rom, 1, g_romsz, f);
    fclose(f);
    logf_("rom del zip copiada a %s", g_core_path);
    return g_core_path;
}

static int core_load(void)
{
    struct retro_game_info gi;
    if (g_core_loaded) return 1;
    memset(&gi, 0, sizeof gi);
    gi.path = core_rom_path();
    gi.data = g_rom;
    gi.size = g_romsz;
    if (!retro_load_game(&gi)) { g_err = "EL NUCLEO NO PUDO CARGAR LA ROM"; return 0; }
    retro_set_controller_port_device(0, RETRO_DEVICE_JOYPAD);
    retro_set_controller_port_device(1, RETRO_DEVICE_JOYPAD);
    core_log_av();
    g_core_loaded = 1;
    return 1;
}

/* 2 VS 2: 4 mandos con el adaptador que elige el host (4-Way Play, Team Player o J-Cart).
 * Snes9x 2010 solo reparte las 4 entradas en los juegos de su lista interna (Super Bomberman 3 esta); en los demas el
 * multitap copia al jugador 2. Necesita GET_INPUT_BITMASKS (ver env_cb). */
static int core_load4(void)
{
    struct retro_game_info gi;
    if (g_core_loaded) return 1;
    memset(&gi, 0, sizeof gi);
    gi.path = core_rom_path();
    gi.data = g_rom;
    gi.size = g_romsz;
    if (!retro_load_game(&gi)) { g_err = "EL NUCLEO NO PUDO CARGAR LA ROM"; return 0; }
    if (g_adapter == ADP_WAY) {
        retro_set_controller_port_device(0, SEGA_DEV_6B_WAYPLAY);          /* 4-Way Play: jugadores 1 a 4 */
    } else if (g_adapter == ADP_TEAM) {
        retro_set_controller_port_device(0, SEGA_DEV_6B_TEAM);             /* Team Player en el puerto 1: jugadores 1 a 4 */
        retro_set_controller_port_device(1, RETRO_DEVICE_NONE);
    } else {
        retro_set_controller_port_device(0, RETRO_DEVICE_JOYPAD);          /* sin adaptador: 2 puertos (+2 mas si es J-Cart) */
        retro_set_controller_port_device(1, RETRO_DEVICE_JOYPAD);
    }
    logf_("4 jugadores: adaptador %s", adapter_names[g_adapter]);
    core_log_av();
    g_core_loaded = 1;
    return 1;
}

static void core_unload(void)
{
    if (g_core_loaded) { retro_unload_game(); g_core_loaded = 0; }
}

/* ------------------------------------------------------------------ */
/* v1.9: guardado de bateria (SRAM) - SOLO en el modo SOLO              */
/* Archivo: USRDIR/saves/<CRC32 de la ROM>.srm (asi renombrar la ROM no pierde el guardado).                      */
/* En online NO se carga ni se guarda nada: las dos consolas tienen que empezar con la misma memoria, si no se       */
/* desincronizan, y ademas una partida online no debe pisar tu guardado.                                          */
/* ------------------------------------------------------------------ */
#define SRAM_MAX 0x20000
static uint8_t g_sram_last[SRAM_MAX];     /* lo ultimo escrito en disco (para guardar solo si cambio) */
static size_t  g_sram_lastsz;
static int     g_sram_on;                 /* 1 = esta partida guarda (solo SOLO, y solo si el juego tiene bateria) */

static void sram_path(char *out, size_t cap)
{
    snprintf(out, cap, "%s/saves/%08X.srm", g_dir, (unsigned)g_romcrc);
}

static uint8_t *sram_ptr(size_t *sz)
{
    void *p = retro_get_memory_data(RETRO_MEMORY_SAVE_RAM);
    size_t n = retro_get_memory_size(RETRO_MEMORY_SAVE_RAM);
    if (!p || n == 0 || n > SRAM_MAX) return NULL;
    *sz = n;
    return (uint8_t *)p;
}

/* Llamar justo despues de core_load() en el modo SOLO: carga el guardado si existe */
static void sram_begin(void)
{
    size_t n = 0, fsz = 0;
    uint8_t *p, *buf = NULL;
    char path[420], tmp[440];
    int got;
    g_sram_on = 0; g_sram_lastsz = 0;
    p = sram_ptr(&n);
    if (!p) { logf_("guardado: este juego no usa memoria de bateria"); return; }
    g_sram_on = 1;
    sram_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    got = read_whole_file(path, &buf, &fsz);
    if (!got) got = read_whole_file(tmp, &buf, &fsz);          /* si se corto la luz justo al guardar, queda el .tmp completo */
    if (got) {
        if (fsz == n) { memcpy(p, buf, n); logf_("guardado: cargado %s (%u bytes)", path, (unsigned)n); }
        else {
            char old[450];
            snprintf(old, sizeof old, "%s.old", path);
            remove(old);
            rename(path, old);                                   /* no lo borro: queda como .old */
            logf_("AVISO: el guardado tenia %u bytes y el juego pide %u: lo movi a .old y empiezo de cero", (unsigned)fsz, (unsigned)n);
        }
        free(buf);
    } else {
        logf_("guardado: partida nueva (aun no hay %s)", path);
    }
    memcpy(g_sram_last, p, n);
    g_sram_lastsz = n;
}

/* Escribe el guardado si cambio desde la ultima vez (force = siempre). */
static void sram_save(int force)
{
    size_t n = 0;
    uint8_t *p;
    char dir[320], path[420], tmp[440];
    FILE *f;
    int ok;
    if (!g_sram_on) return;
    p = sram_ptr(&n);
    if (!p || n != g_sram_lastsz) return;
    if (!force && !memcmp(p, g_sram_last, n)) return;
    snprintf(dir, sizeof dir, "%s/saves", g_dir);
    mkdir(dir, 0777);
    sram_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    f = fopen(tmp, "wb");
    if (!f) { logf_("AVISO: no pude crear %s (errno=%d)", tmp, errno); return; }
    ok = fwrite(p, 1, n, f) == n;
    if (fclose(f) != 0) ok = 0;
    if (!ok) { logf_("AVISO: no pude escribir el guardado"); remove(tmp); return; }
    remove(path);
    if (rename(tmp, path) != 0) { logf_("AVISO: no pude renombrar el guardado (queda %s)", tmp); return; }
    memcpy(g_sram_last, p, n);
    logf_("guardado: escrito %s (%u bytes)", path, (unsigned)n);
}

/* ------------------------------------------------------------------ */
/* v1.9.1: estados guardados (savestates) - SOLO en el modo SOLO         */
/* Archivo: USRDIR/saves/<CRC32 de la ROM>_<ranura 1..3>.sta. En online NO existen (las dos consolas tendrian que     */
/* cargar el mismo estado a la vez y se desincronizarian).                                                         */
/* ------------------------------------------------------------------ */
#define STATE_SLOTS 6                     /* v0.2.8: 6 ranuras (antes 3); las 1 a 3 de antes siguen siendo las mismas */
#define STATE_MAX   0x200000
static int  g_state_slot;                 /* ranura elegida en el menu (0..STATE_SLOTS-1); se recuerda mientras la app esta abierta */
static char g_toast[48];                  /* aviso corto sobre la imagen (guardado, cargado, error) */
static int  g_toast_n;

static void toast(const char *s) { snprintf(g_toast, sizeof g_toast, "%s", s); g_toast_n = 150; }

/* ------------------------------------------------------------------ */
/* v0.3.5: capturas de pantalla (L2 del mando 1, en partida)            */
/* USRDIR/screenshots/<ROM>_NNNN.png, del mismo tamano que la imagen del juego en la TV (pantalla elegida en OPCIONES).   */
/* PNG comprimido: filtro Sub o Arriba por fila (lo que de menos) + deflate con codigos fijos y busqueda de repeticiones  */
/* (ventana de 32 KB). Las filas repetidas por el zoom y los pixeles repetidos por el ancho quedan casi en nada.          */
/* Solo es local: no toca la red ni el juego (en online cada consola captura lo suyo).                                    */
/* ------------------------------------------------------------------ */
static uint32_t g_png_tab[256];
static int      g_png_tab_ok;

static uint32_t png_crc_upd(uint32_t c, const uint8_t *d, size_t n)
{
    if (!g_png_tab_ok) {
        uint32_t i;
        int k;
        for (i = 0; i < 256; i++) {
            uint32_t v = i;
            for (k = 0; k < 8; k++) v = (v & 1u) ? (0xEDB88320u ^ (v >> 1)) : (v >> 1);
            g_png_tab[i] = v;
        }
        g_png_tab_ok = 1;
    }
    while (n--) c = g_png_tab[(c ^ *d++) & 0xFFu] ^ (c >> 8);
    return c;
}

static void png_be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

/* salida del deflate: se junta en un buffer y se escribe en trozos IDAT de hasta 64 KB */
#define ZW_CHUNK 65536
typedef struct {
    FILE    *f;
    uint8_t  buf[ZW_CHUNK + 16];
    size_t   n;
    uint32_t bb;
    int      bc, ok;
} ZWriter;

static void zw_flush(ZWriter *z)
{
    uint8_t h[8], t[4];
    uint32_t crc;
    if (!z->n || !z->ok) { z->n = 0; return; }
    png_be32(h, (uint32_t)z->n); memcpy(h + 4, "IDAT", 4);
    crc = png_crc_upd(0xFFFFFFFFu, h + 4, 4);
    crc = png_crc_upd(crc, z->buf, z->n);
    png_be32(t, ~crc);
    if (fwrite(h, 1, 8, z->f) != 8 || fwrite(z->buf, 1, z->n, z->f) != z->n || fwrite(t, 1, 4, z->f) != 4) z->ok = 0;
    z->n = 0;
}

static void zw_byte(ZWriter *z, uint8_t b) { z->buf[z->n++] = b; if (z->n >= ZW_CHUNK) zw_flush(z); }

static void zw_bits(ZWriter *z, uint32_t v, int n)           /* n <= 24; bits en orden LSB primero (deflate) */
{
    z->bb |= v << z->bc;
    z->bc += n;
    while (z->bc >= 8) { zw_byte(z, (uint8_t)z->bb); z->bb >>= 8; z->bc -= 8; }
}

static uint32_t zw_rev(uint32_t c, int n) { uint32_t r = 0; while (n--) { r = (r << 1) | (c & 1u); c >>= 1; } return r; }

static void zw_sym(ZWriter *z, int s)                         /* codigo fijo de literal/largo (RFC 1951 3.2.6) */
{
    if (s < 144)      zw_bits(z, zw_rev(0x30u + (uint32_t)s, 8), 8);
    else if (s < 256) zw_bits(z, zw_rev(0x190u + (uint32_t)(s - 144), 9), 9);
    else if (s < 280) zw_bits(z, zw_rev((uint32_t)(s - 256), 7), 7);
    else              zw_bits(z, zw_rev(0xC0u + (uint32_t)(s - 280), 8), 8);
}

static const uint16_t zl_base[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
static const uint8_t  zl_ext[29]  = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
static const uint16_t zd_base[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
static const uint8_t  zd_ext[30]  = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };

static void zw_match(ZWriter *z, int len, int dist)
{
    int i = 28, j = 29;
    while (zl_base[i] > len) i--;
    zw_sym(z, 257 + i);
    if (zl_ext[i]) zw_bits(z, (uint32_t)(len - zl_base[i]), zl_ext[i]);
    while (zd_base[j] > dist) j--;
    zw_bits(z, zw_rev((uint32_t)j, 5), 5);
    if (zd_ext[j]) zw_bits(z, (uint32_t)(dist - zd_base[j]), zd_ext[j]);
}

#define ZH_BITS 15
#define ZH_SIZE (1 << ZH_BITS)
#define ZWIN    32768
static int32_t g_zh_head[ZH_SIZE];
static int32_t g_zh_prev[ZWIN];

/* comprime d[0..n) como un solo bloque deflate de codigos fijos (sin la cabecera zlib) */
static void zw_deflate(ZWriter *z, const uint8_t *d, size_t n)
{
    size_t i = 0;
    int k;
    for (k = 0; k < ZH_SIZE; k++) g_zh_head[k] = -1;
    zw_bits(z, 1, 1);                                          /* ultimo bloque */
    zw_bits(z, 1, 2);                                          /* tipo 1 = codigos fijos */
#define ZH(p) ((((uint32_t)(p)[0] << 10) ^ ((uint32_t)(p)[1] << 5) ^ (uint32_t)(p)[2]) & (ZH_SIZE - 1))
    while (i < n) {
        int best = 0, bd = 0;
        if (i + 3 <= n) {
            uint32_t h = ZH(d + i);
            int32_t cand = g_zh_head[h];
            int chain = 24;
            size_t maxl = n - i < 258 ? n - i : 258;
            while (cand >= 0 && i - (size_t)cand <= ZWIN && chain-- > 0) {
                const uint8_t *a = d + cand, *b = d + i;
                if (a[best] == b[best] && a[0] == b[0] && a[1] == b[1]) {
                    size_t l = 2;
                    while (l < maxl && a[l] == b[l]) l++;
                    if ((int)l > best) { best = (int)l; bd = (int)(i - (size_t)cand); if (l == maxl) break; }
                }
                {
                    int32_t nx = g_zh_prev[cand & (ZWIN - 1)];
                    if (nx >= cand) break;                     /* casilla ya reutilizada (fuera de la ventana) */
                    cand = nx;
                }
            }
            g_zh_prev[i & (ZWIN - 1)] = g_zh_head[h];
            g_zh_head[h] = (int32_t)i;
        }
        if (best >= 3) {
            size_t e = i + (size_t)best, p;
            zw_match(z, best, bd);
            for (p = i + 1; p < e; p++) {
                if (p + 3 <= n) { uint32_t h = ZH(d + p); g_zh_prev[p & (ZWIN - 1)] = g_zh_head[h]; g_zh_head[h] = (int32_t)p; }
            }
            i = e;
        } else {
            zw_sym(z, d[i]);
            i++;
        }
    }
#undef ZH
    zw_sym(z, 256);                                            /* fin del bloque */
    if (z->bc > 0) { zw_byte(z, (uint8_t)z->bb); z->bb = 0; z->bc = 0; }
}

static int g_shotj_vx, g_shotj_vy, g_shotj_vw = SCR_W, g_shotj_vh = SCR_H, g_shotj_dh = 720;   /* region de la imagen y alto de pantalla de la captura */
/* Escribe el lienzo 'fb' (320x240) como PNG RGB escalado igual que canvas_blit_cpu (modo mode, ancho de pantalla dw, vertical z).
 * 1 = bien (con el ancho y el alto en outw y outh), 0 = fallo (el archivo parcial se borra) */
static int shot_write_png(const char *path, const uint32_t *fb, int mode, int dw, int z, int *outw, int *outh)
{
    static const uint8_t sig[8]  = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    static const uint8_t iend[12] = { 0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82 };
    static int cm[COLMAP_MAX];
    static uint8_t cur[3 * COLMAP_MAX], prv[3 * COLMAP_MAX];
    int ow, oh;
    int svx = g_shotj_vx, svy = g_shotj_vy, svw = g_shotj_vw, svh = g_shotj_vh, lasts = -1;
    int rowb, x, y, k, ok;
    uint8_t hd[33], tail[4];
    uint8_t *raw, *p;
    uint32_t ad_a = 1, ad_b = 0;
    size_t rn, j;
    ZWriter *zw;
    FILE *f;
    (void)z;
    vis_geom(mode, dw, g_shotj_dh, svw, svh, &ow, &oh);
    if (ow < 1) return 0;
    rowb = 3 * ow;
    rn = (size_t)oh * (size_t)(1 + rowb);
    raw = (uint8_t *)malloc(rn);
    zw = (ZWriter *)malloc(sizeof *zw);
    if (!raw || !zw) { free(raw); free(zw); return 0; }
    for (x = 0; x < ow; x++) cm[x] = svx + x * svw / ow;
    /* 1) filas filtradas: la primera copia de cada fila del juego elige Sub o Arriba (la suma menor); las copias del zoom = Arriba (todo 0) */
    p = raw;
    memset(prv, 0, (size_t)rowb);
    for (y = 0; y < oh; y++) {
        int sy = svy + y * svh / oh;
        const uint32_t *src = fb + sy * SCR_W;
        uint8_t *q = cur;
        unsigned long su = 0, sp = 0;
        if (y > 0 && sy == lasts) { *p++ = 2; memset(p, 0, (size_t)rowb); p += rowb; continue; }
        lasts = sy;
        for (x = 0; x < ow; x++) { uint32_t px = src[cm[x]]; *q++ = (uint8_t)(px >> 16); *q++ = (uint8_t)(px >> 8); *q++ = (uint8_t)px; }
        for (x = 0; x < rowb; x++) {
            int du = (int8_t)(uint8_t)(cur[x] - (y ? prv[x] : 0)), ds = (int8_t)(uint8_t)(cur[x] - (x >= 3 ? cur[x - 3] : 0));
            su += (unsigned long)(du < 0 ? -du : du);
            sp += (unsigned long)(ds < 0 ? -ds : ds);
        }
        if (y > 0 && su <= sp) {
            *p++ = 2;
            for (x = 0; x < rowb; x++) *p++ = (uint8_t)(cur[x] - prv[x]);
        } else {
            *p++ = 1;
            for (x = 0; x < rowb; x++) *p++ = (uint8_t)(cur[x] - (x >= 3 ? cur[x - 3] : 0));
        }
        memcpy(prv, cur, (size_t)rowb);
    }
    for (j = 0; j < rn; ) {                                    /* Adler-32 de los datos sin comprimir */
        size_t m = rn - j > 5552 ? 5552 : rn - j, e = j + m;
        for (; j < e; j++) { ad_a += raw[j]; ad_b += ad_a; }
        ad_a %= 65521u; ad_b %= 65521u;
    }
    f = fopen(path, "wb");
    if (!f) { free(raw); free(zw); return 0; }
    memcpy(hd, sig, 8);
    png_be32(hd + 8, 13); memcpy(hd + 12, "IHDR", 4);
    png_be32(hd + 16, (uint32_t)ow); png_be32(hd + 20, (uint32_t)oh);
    hd[24] = 8; hd[25] = 2; hd[26] = 0; hd[27] = 0; hd[28] = 0;                 /* 8 bits, RGB, sin interlace */
    png_be32(hd + 29, ~png_crc_upd(0xFFFFFFFFu, hd + 12, 17));
    ok = fwrite(hd, 1, 33, f) == 33;
    /* 2) zlib: cabecera + deflate + Adler-32, repartido en trozos IDAT */
    memset(zw, 0, sizeof *zw);
    zw->f = f; zw->ok = ok;
    zw_byte(zw, 0x78); zw_byte(zw, 0x01);
    zw_deflate(zw, raw, rn);
    png_be32(tail, (ad_b << 16) | ad_a);
    for (k = 0; k < 4; k++) zw_byte(zw, tail[k]);
    zw_flush(zw);
    ok = zw->ok;
    ok = ok && fwrite(iend, 1, 12, f) == 12;
    if (fclose(f) != 0) ok = 0;
    free(raw); free(zw);
    if (!ok) { remove(path); return 0; }
    if (outw) *outw = ow;
    if (outh) *outh = oh;
    return 1;
}

static int file_exists(const char *path) { FILE *f = fopen(path, "rb"); if (!f) return 0; fclose(f); return 1; }

static char g_shot_last[48];                  /* ROM de la ultima captura y su ultimo numero (para no revisar desde el 1 cada vez) */
static int  g_shot_n;

/* v0.3.6: la captura se guarda en un hilo aparte. El hilo principal solo copia la imagen (256x240, menos de 1 ms) y sigue;
 * el PNG (filtro + deflate) y la escritura al disco los hace el hilo. Asi el juego no se detiene y en online el otro no espera.
 * El hilo no toca nada del juego ni de la red, no escribe en el log ni en la pantalla: deja el resultado y el hilo principal
 * lo anota y avisa (shot_poll, una vez por cuadro). Solo hay una captura en curso a la vez. */
static uint32_t g_shotj_fb[SCR_W * SCR_H];    /* copia de la imagen para el hilo */
static char     g_shotj_base[48];             /* nombre de la ROM ya limpio */
static int      g_shotj_mode, g_shotj_dw, g_shotj_z;
static int      g_shotj_busy;                 /* 1 = hay un hilo trabajando (solo lo cambia el hilo principal) */
static volatile int g_shotj_done;             /* lo pone el hilo al terminar */
static int      g_shotj_n, g_shotj_w, g_shotj_h;   /* resultado: numero (0 = fallo), ancho y alto */
static uint32_t g_shotj_t0, g_shotj_ms;       /* inicio y duracion del guardado */
static unsigned long long g_shotj_pause_us;   /* lo que se detuvo el hilo principal (copia + crear el hilo) */
static char     g_shotj_msg[520];             /* aviso de error del hilo (vacio = bien) */
static int      g_shotj_bg;                   /* 1 = se guardo en el hilo, 0 = sin hilo */

/* trabajo del hilo: numero libre, PNG temporal, renombrar. Usa solo las copias de arriba. */
static void shot_job(void)
{
    char dir[320], path[420], tmp[440];
    int n, w = 0, h = 0;
    g_shotj_msg[0] = 0;
    g_shotj_n = 0;
    snprintf(dir, sizeof dir, "%s/screenshots", g_dir);
    mkdir(dir, 0777);
    if (strcmp(g_shotj_base, g_shot_last)) { snprintf(g_shot_last, sizeof g_shot_last, "%s", g_shotj_base); g_shot_n = 0; }
    for (n = g_shot_n + 1; n < 10000; n++) {
        snprintf(path, sizeof path, "%s/%s_%04d.png", dir, g_shotj_base, n);
        if (!file_exists(path)) break;
    }
    if (n >= 10000) { snprintf(g_shotj_msg, sizeof g_shotj_msg, "AVISO: captura: ya hay 9999 capturas de este juego"); goto fin; }
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (!shot_write_png(tmp, g_shotj_fb, g_shotj_mode, g_shotj_dw, g_shotj_z, &w, &h)) {
        snprintf(g_shotj_msg, sizeof g_shotj_msg, "AVISO: captura: no pude escribir %s (errno=%d)", tmp, errno); goto fin;
    }
    remove(path);
    if (rename(tmp, path) != 0) { snprintf(g_shotj_msg, sizeof g_shotj_msg, "AVISO: captura: no pude renombrar (queda %s)", tmp); goto fin; }
    g_shot_n = n;
    g_shotj_n = n; g_shotj_w = w; g_shotj_h = h;
    snprintf(g_shotj_msg, sizeof g_shotj_msg, "%s", path);
fin:
    g_shotj_ms = now_ms() - g_shotj_t0;
}

#ifdef NESNET_PS3
static sys_ppu_thread_t g_shotj_tid;
static void shot_thread(void *a)
{
    (void)a;
    shot_job();
    __sync_synchronize();                     /* el resultado queda escrito antes de avisar */
    g_shotj_done = 1;
    sysThreadExit(0);
}
/* prioridad 1500: menos que el hilo principal (1000), para no quitarle tiempo al juego; la PS3 tiene 2 hilos de hardware */
static int shot_thread_start(void) { return sysThreadCreate(&g_shotj_tid, shot_thread, NULL, 1500, 0x20000, THREAD_JOINABLE, (char *)"captura") == 0; }
static void shot_thread_join(void) { u64 r = 0; sysThreadJoin(g_shotj_tid, &r); }
#else
static pthread_t g_shotj_tid;
static void *shot_thread(void *a)
{
    (void)a;
    { const char *e = getenv("NESNET_SHOTSLOW"); if (e) usleep((useconds_t)atoi(e) * 1000u); }   /* prueba: hilo lento a proposito */
    shot_job();
    __sync_synchronize();
    g_shotj_done = 1;
    return NULL;
}
static int shot_thread_start(void) { if (getenv("NESNET_SHOTNOTHREAD")) return 0; return pthread_create(&g_shotj_tid, NULL, shot_thread, NULL) == 0; }
static void shot_thread_join(void) { pthread_join(g_shotj_tid, NULL); }
#endif

/* anota en el log y avisa en pantalla el resultado de la ultima captura */
static void shot_report(void)
{
    char tb[48];
    if (g_shotj_n > 0) {
        logf_("captura: guardada %s (%dx%d, pantalla=%s) en %u ms %s; el juego se detuvo %u us",
              g_shotj_msg, g_shotj_w, g_shotj_h, screen_names[g_shotj_mode], (unsigned)g_shotj_ms,
              g_shotj_bg ? "en segundo plano" : "sin hilo", (unsigned)g_shotj_pause_us);
        snprintf(tb, sizeof tb, "CAPTURA GUARDADA %04d", g_shotj_n);
    } else {
        logf_("%s", g_shotj_msg[0] ? g_shotj_msg : "AVISO: captura: fallo");
        snprintf(tb, sizeof tb, "NO SE PUDO GUARDAR LA CAPTURA");
    }
    toast(tb);
}

/* una vez por cuadro: si el hilo ya termino, lo recoge y avisa */
static void shot_poll(void)
{
    if (!g_shotj_busy || !g_shotj_done) return;
    __sync_synchronize();
    shot_thread_join();
    g_shotj_busy = 0;
    shot_report();
}

/* espera a que termine la captura en curso (al salir de la partida, para que el visor la vea entera) */
static void shot_wait(void)
{
    if (!g_shotj_busy) return;
    shot_thread_join();
    __sync_synchronize();
    g_shotj_busy = 0;
    shot_report();
}

/* Toma la captura de la imagen del juego (g_fb, todavia sin textos): copia y la guarda el hilo */
static void shot_do(void)
{
    int dw = 1280, dh = 720, z = 3, k = 0;
    size_t len, dot, j;
    unsigned long long u0 = now_us();
    if (g_shotj_busy) {                       /* todavia se guarda la anterior (L2 muy seguido): esta no se toma */
        logf_("captura: L2 ignorado, todavia se guarda la anterior");
        toast("ESPERA: GUARDANDO LA CAPTURA ANTERIOR");
        return;
    }
    shot_geometry(&dw, &dh, &z);
    g_shotj_mode = g_cfg.render ? g_screen : 0;   /* con el dibujo por GPU la pantalla siempre es ORIGINAL */
    g_shotj_dw = dw; g_shotj_z = z; g_shotj_dh = dh;
    g_shotj_vx = g_vx; g_shotj_vy = g_vy; g_shotj_vw = g_vw; g_shotj_vh = g_vh;
    /* nombre: la ROM sin extension; solo letras, numeros, - y _ (lo demas pasa a _) */
    len = strlen(g_rom_name);
    dot = len;
    for (j = len; j > 0; j--) if (g_rom_name[j - 1] == '.') { dot = j - 1; break; }
    if (dot == 0) dot = len;
    for (j = 0; j < dot && k < 40; j++) {
        char c = g_rom_name[j];
        g_shotj_base[k++] = (char)(((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || c == '_') ? c : '_');
    }
    g_shotj_base[k] = 0;
    if (!g_shotj_base[0]) snprintf(g_shotj_base, sizeof g_shotj_base, "captura");
    memcpy(g_shotj_fb, g_fb, sizeof g_shotj_fb);
    (void)png_crc_upd(0, NULL, 0);            /* la tabla del CRC se arma aqui, no en el hilo */
    g_shotj_t0 = now_ms();
    g_shotj_done = 0;
    __sync_synchronize();
    if (shot_thread_start()) {
        g_shotj_busy = 1;
        g_shotj_bg = 1;
        g_shotj_pause_us = now_us() - u0;
    } else {                                  /* sin hilo: se guarda aqui mismo, como en la v0.3.5 */
        logf_("AVISO: captura: no pude crear el hilo; se guarda sin hilo (el juego se detiene un momento)");
        g_shotj_bg = 0;
        shot_job();
        g_shotj_pause_us = now_us() - u0;
        shot_report();
    }
}

static void state_path(int slot, char *out, size_t cap)
{
    snprintf(out, cap, "%s/saves/%08X_%d.sta", g_dir, (unsigned)g_romcrc, slot + 1);
}

static int state_exists(int slot)
{
    char path[420];
    FILE *f;
    state_path(slot, path, sizeof path);
    f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

static int state_save(int slot)
{
    size_t n = retro_serialize_size();
    uint8_t *buf;
    char dir[320], path[420], tmp[440];
    FILE *f;
    int ok;
    if (n == 0 || n > STATE_MAX) { logf_("AVISO: estado: el nucleo pide %u bytes (no valido)", (unsigned)n); return 0; }
    buf = (uint8_t *)malloc(n);
    if (!buf) { logf_("AVISO: estado: sin memoria para %u bytes", (unsigned)n); return 0; }
    if (!retro_serialize(buf, n)) { free(buf); logf_("AVISO: estado: el nucleo no pudo guardar"); return 0; }
    snprintf(dir, sizeof dir, "%s/saves", g_dir);
    mkdir(dir, 0777);
    state_path(slot, path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    f = fopen(tmp, "wb");
    if (!f) { free(buf); logf_("AVISO: no pude crear %s (errno=%d)", tmp, errno); return 0; }
    ok = fwrite(buf, 1, n, f) == n;
    if (fclose(f) != 0) ok = 0;
    if (!ok) { free(buf); remove(tmp); logf_("AVISO: no pude escribir el estado"); return 0; }
    remove(path);
    if (rename(tmp, path) != 0) { free(buf); logf_("AVISO: no pude renombrar el estado (queda %s)", tmp); return 0; }
    logf_("estado: guardado ranura %d (%u bytes, crc %08X)", slot + 1, (unsigned)n, (unsigned)crc32_buf(buf, n));
    free(buf);
    return 1;
}

static int state_load(int slot)
{
    size_t n = retro_serialize_size(), fsz = 0;
    uint8_t *buf = NULL;
    char path[420];
    int ok;
    state_path(slot, path, sizeof path);
    if (!read_whole_file(path, &buf, &fsz)) { logf_("estado: la ranura %d esta vacia", slot + 1); return -1; }
    if (fsz != n) {
        free(buf);
        logf_("AVISO: estado: la ranura %d tiene %u bytes y el nucleo pide %u: no la cargo", slot + 1, (unsigned)fsz, (unsigned)n);
        return 0;
    }
    ok = retro_unserialize(buf, fsz) ? 1 : 0;
    logf_("estado: cargada ranura %d (%u bytes, crc %08X) %s", slot + 1, (unsigned)fsz, (unsigned)crc32_buf(buf, fsz), ok ? "OK" : "FALLO");
    free(buf);
    return ok;
}

/* v0.2.7: lee la ranura a memoria (para mandarsela al amigo en ONLINE). 1 = bien (el que llama libera *buf) */
static int state_read(int slot, uint8_t **buf, size_t *n)
{
    size_t want = retro_serialize_size(), fsz = 0;
    char path[420];
    uint8_t *b = NULL;
    state_path(slot, path, sizeof path);
    if (!read_whole_file(path, &b, &fsz)) { logf_("estado: la ranura %d esta vacia", slot + 1); return 0; }
    if (fsz != want || fsz == 0 || fsz > STATE_MAX) {
        free(b);
        logf_("AVISO: estado: la ranura %d tiene %u bytes y el nucleo pide %u: no la cargo", slot + 1, (unsigned)fsz, (unsigned)want);
        return 0;
    }
    *buf = b;
    *n = fsz;
    return 1;
}

static void step_frame(uint16_t p1, uint16_t p2)
{
    g_pad[0] = p1;
    g_pad[1] = p2;
    retro_run();
}

/* 4 mandos (puerto 1 + multitap del puerto 2) */
static void step_frame4(uint16_t p1, uint16_t p2, uint16_t p3, uint16_t p4)
{
    g_pad[0] = p1;
    g_pad[1] = p2;
    g_pad[2] = p3;
    g_pad[3] = p4;
    g_pad[4] = 0;
    {
        unsigned long long pf_a = now_us();
        retro_run();
        pf_run_cur += now_us() - pf_a;
    }
}

/* ------------------------------------------------------------------ */
/* Red: mensajes de 16 bytes, TCP, poll() con espera propia            */
/* ------------------------------------------------------------------ */
enum { M_HELLO = 1, M_PING, M_PONG, M_CFG, M_START, M_INPUT, M_QUIT, M_REJECT, M_RESET, M_STATE, M_GAME, M_PADS };   /* M_RESET (frame = cuadro en que ambos reinician); v0.3.9: M_GAME (cambio de juego), M_PADS ("2 EN MANDO 1": frame = cuadro F en que los dos lo aplican, v1 = 0/1) */
/* v0.2.7: M_STATE = el host manda un estado guardado: frame = cuadro en que los dos lo cargan, v1 = bytes, v2 = CRC32 de los datos;
 * justo despues de este mensaje de 20 bytes vienen v1 bytes sin marco (ver net_send_raw / net_recv_raw).
 * M_PING durante una partida es solo un "sigo aqui" (el otro lado lo ignora): se manda cada 2 s con el menu de R2 abierto. */

typedef struct {
    uint8_t  type, a;
    uint16_t input;
    uint32_t frame, v1, v2, v3;     /* v3: en M_INPUT, los 2 mandos de la consola (16 bits cada uno) */
} Msg;

static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static uint32_t get32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

static int net_send(const Msg *m)
{
    uint8_t b[MSG_SIZE];
    int off = 0;
    memset(b, 0, sizeof b);
    b[0] = m->type; b[1] = m->a; b[2] = m->input >> 8; b[3] = m->input & 0xFF;
    put32(b + 4, m->frame); put32(b + 8, m->v1); put32(b + 12, m->v2); put32(b + 16, m->v3);
#ifdef NESNET_HOST
    { const char *j = getenv("NESNET_JITTER_MS"); if (j && atoi(j) > 0) sleep_ms(rand() % (atoi(j) + 1)); }
#endif
    while (off < MSG_SIZE) {
        int n = (int)send(g_net, (const char *)b + off, MSG_SIZE - off, 0);
        if (n <= 0) return 0;
        off += n;
    }
    return 1;
}

/* Espera a que 'fd' tenga evento; 1 = listo, 0 = agotado, -1 = error */
static int fd_wait(int fd, short ev, int timeout_ms)
{
    uint32_t t0 = now_ms();
    for (;;) {
        struct pollfd p;
        int r;
        p.fd = fd; p.events = ev; p.revents = 0;
        r = poll(&p, 1, 0);
        if (r < 0) return -1;
        if (r > 0) return 1;
        if ((int)(now_ms() - t0) >= timeout_ms) return 0;
        pump();
        if (!g_running) return -1;
        sleep_ms(2);
    }
}

/* 1 = mensaje, 0 = tiempo agotado, -1 = error / conexion cerrada */
static int net_recv(Msg *m, int timeout_ms)
{
    uint32_t t0 = now_ms();
    for (;;) {
        if (g_rxlen >= MSG_SIZE) {
            const uint8_t *b = g_rx;
            m->type = b[0]; m->a = b[1]; m->input = (uint16_t)((b[2] << 8) | b[3]);
            m->frame = get32(b + 4); m->v1 = get32(b + 8); m->v2 = get32(b + 12); m->v3 = get32(b + 16);
            memmove(g_rx, g_rx + MSG_SIZE, g_rxlen - MSG_SIZE);
            g_rxlen -= MSG_SIZE;
            return 1;
        }
        {
            int left = timeout_ms - (int)(now_ms() - t0);
            int r = fd_wait(g_net, POLLIN, left > 0 ? left : 0);
            int n;
            if (r < 0) return -1;
            if (r == 0) return 0;
            n = (int)recv(g_net, (char *)g_rx + g_rxlen, (int)sizeof g_rx - g_rxlen, 0);
            if (n <= 0) return -1;
            g_rxlen += n;
        }
    }
}

/* v0.2.7: bloques grandes sin marco (estados guardados), justo despues de un mensaje M_STATE. net_recv_raw primero vacia lo que
 * net_recv ya dejo leido en g_rx (el mensaje y los primeros bytes pueden llegar juntos). Cada espera se renueva con cada trozo
 * recibido o enviado: se rinde solo si pasan 20 s sin avanzar nada. */
static int net_send_raw(const uint8_t *src, size_t len)
{
    size_t off = 0;
    uint32_t t0 = now_ms();
    while (off < len) {
        int r = fd_wait(g_net, POLLOUT, 100), n;
        size_t chunk = len - off > 16384 ? 16384 : len - off;
        if (r < 0) return 0;
        if (r == 0) { if ((int)(now_ms() - t0) > 20000) return 0; continue; }
        n = (int)send(g_net, (const char *)src + off, chunk, 0);
        if (n <= 0) return 0;
        off += (size_t)n;
        t0 = now_ms();
    }
    return 1;
}

static int net_recv_raw(uint8_t *dst, size_t len)
{
    size_t got = 0;
    uint32_t t0 = now_ms();
    if (g_rxlen > 0) {
        size_t k = (size_t)g_rxlen < len ? (size_t)g_rxlen : len;
        memcpy(dst, g_rx, k);
        memmove(g_rx, g_rx + k, (size_t)g_rxlen - k);
        g_rxlen -= (int)k;
        got = k;
    }
    while (got < len) {
        int r = fd_wait(g_net, POLLIN, 200), n;
        size_t want = len - got > 65536 ? 65536 : len - got;
        if (r < 0) return 0;
        if (r == 0) { if ((int)(now_ms() - t0) > 20000) return 0; continue; }
        n = (int)recv(g_net, (char *)dst + got, (int)want, 0);
        if (n <= 0) return 0;
        got += (size_t)n;
        t0 = now_ms();
    }
    return 1;
}

static void sock_nonblock(int fd, int on)
{
#ifdef NESNET_PS3
    int v = on;
    setsockopt(fd, SOL_SOCKET, SO_NBIO, &v, sizeof v);
#else
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
#endif
}

static void sock_nodelay(int fd)
{
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);   /* si falla, no pasa nada */
}

/* v1.6: diagnostico de connect. kind: 0 ok, 1 sin respuesta (timeout), 2 rechazado o error de red, 3 sin socket */
static int      g_conn_kind;
static int      g_conn_err;
static uint32_t g_conn_ms;

static int tcp_connect(uint32_t ip, int port, int timeout_ms)
{
    struct sockaddr_in a;
    uint32_t t0 = now_ms();
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    g_conn_kind = 0; g_conn_err = 0; g_conn_ms = 0;
    if (fd < 0) { g_conn_kind = 3; g_conn_err = errno; goto fail; }
    sock_nonblock(fd, 1);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(ip);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        int err = 0, r;
        socklen_t l = sizeof err;
        r = fd_wait(fd, POLLOUT, timeout_ms);
        if (r <= 0) { g_conn_kind = (r == 0) ? 1 : 2; closesocket(fd); goto fail; }
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &l) == 0 && err != 0) {
            g_conn_kind = 2; g_conn_err = err; closesocket(fd); goto fail;
        }
    }
    sock_nonblock(fd, 0);
    sock_nodelay(fd);
    g_conn_ms = now_ms() - t0;
    return fd;
fail:
    g_conn_ms = now_ms() - t0;
    logf_("connect %u.%u.%u.%u:%d FALLO: %s (error=%d) tras %u ms",
          (unsigned)(ip >> 24), (unsigned)((ip >> 16) & 255), (unsigned)((ip >> 8) & 255), (unsigned)(ip & 255), port,
          g_conn_kind == 1 ? "SIN RESPUESTA (timeout)" : g_conn_kind == 3 ? "NO SE PUDO CREAR EL SOCKET" : "RECHAZADO O ERROR DE RED",
          g_conn_err, (unsigned)g_conn_ms);
    return -1;
}

static int tcp_listen(int port)
{
    struct sockaddr_in a;
    int one = 1, rb, rl;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { logf_("escucha: socket() fallo (errno=%d)", errno); return -1; }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    rb = bind(fd, (struct sockaddr *)&a, sizeof a);
    rl = rb < 0 ? -1 : listen(fd, 1);
    logf_("escucha: puerto TCP %d  bind=%d listen=%d", port, rb, rl);
    if (rb < 0 || rl < 0) { closesocket(fd); return -1; }
    return fd;
}

static int parse_ip(const char *s, uint32_t *out)
{
    unsigned a, b, c, d;
    char tail;
    if (sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) < 4) return 0;
    if (a > 255 || b > 255 || c > 255 || d > 255) return 0;
    *out = (a << 24) | (b << 16) | (c << 8) | d;
    return 1;
}

/* IP publica: GET http://api.ipify.org (devuelve solo la IP en texto) */
static int get_public_ip(uint32_t *ip)
{
    static const char req[] =
        "GET / HTTP/1.0\r\nHost: api.ipify.org\r\nConnection: close\r\n\r\n";
    struct hostent *he;
    uint8_t *b;
    char buf[512];
    int fd, n, len = 0;
    char *body;
    uint32_t sip;

    he = gethostbyname("api.ipify.org");
    if (!he || !he->h_addr_list || !he->h_addr_list[0]) return 0;
    b = (uint8_t *)he->h_addr_list[0];
    sip = ((uint32_t)b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3];
    fd = tcp_connect(sip, 80, 6000);
    if (fd < 0) return 0;
    if (send(fd, req, (int)sizeof req - 1, 0) <= 0) { closesocket(fd); return 0; }
    while (len < (int)sizeof buf - 1 && fd_wait(fd, POLLIN, 6000) > 0) {
        n = (int)recv(fd, buf + len, (int)sizeof buf - 1 - len, 0);
        if (n <= 0) break;
        len += n;
    }
    closesocket(fd);
    buf[len] = 0;
    body = strstr(buf, "\r\n\r\n");
    if (!body) return 0;
    body += 4;
    while (*body == ' ' || *body == '\r' || *body == '\n') body++;
    return parse_ip(body, ip);
}

/* ------------------------------------------------------------------ */
/* UPnP (v1.6): el host abre su puerto TCP en el router y lee la IP del */
/* router. Los pasos (SSDP -> descripcion del router -> llamadas SOAP)  */
/* siguen el netplay de Melee-PS3 (ps3/net/upnp.c, GPLv2 o posterior),  */
/* que ya conecto entre estas dos casas; aqui es una version propia     */
/* sobre los sockets de NesNet.                                         */
/* ------------------------------------------------------------------ */
typedef struct {
    int      router;      /* un router contesto por UPnP */
    int      opened;      /* el puerto lleva a esta consola */
    int      http;        /* estado HTTP del AddPortMapping (0 = no hubo) */
    int      error;       /* codigo de error UPnP (0 = ninguno) */
    uint32_t public_ip;   /* IP WAN que dice el router (0 = no la dio) */
    uint32_t local_ip;    /* IP de esta consola en la LAN (0 = no se pudo leer) */
} Upnp;

#define UPNP_BUF 12288
static char     g_ubuf[UPNP_BUF];
static uint32_t g_ctl_ip;
static int      g_ctl_port;
static char     g_ctl_path[160], g_ctl_svc[96];
static int      g_upnp_added, g_upnp_port;

#define IP4(ip) (unsigned)((ip) >> 24), (unsigned)(((ip) >> 16) & 255), (unsigned)(((ip) >> 8) & 255), (unsigned)((ip) & 255)

static int ip_privada(uint32_t ip)
{
    return (ip >> 24) == 10 || (ip >> 20) == 0xAC1 || (ip >> 16) == 0xC0A8 || (ip >> 22) == ((100u << 2) | 1) ||
           (ip >> 24) == 127 || (ip >> 16) == 0xA9FE || ip == 0;
}

static void sa_fill(struct sockaddr_in *s, uint32_t ip, int port)
{
    memset(s, 0, sizeof *s);
#ifdef NESNET_PS3
    s->sin_len = sizeof *s;               /* PSL1GHT es BSD: con sin_len=0, sendto falla con ENOENT */
#endif
    s->sin_family = AF_INET;
    s->sin_port = htons((uint16_t)port);
    s->sin_addr.s_addr = htonl(ip);
}

/* IP de esta consola en su red local */
static uint32_t local_ip_get(void)
{
#ifdef NESNET_PS3
    static int loaded;
    union net_ctl_info info;
    if (!loaded) { loaded = 1; sysModuleLoad(SYSMODULE_NETCTL); netCtlInit(); }
    if (netCtlGetInfo(NET_CTL_INFO_IP_ADDRESS, &info) < 0) return 0;
    if (inet_addr(info.ip_address) == INADDR_NONE) return 0;
    return ntohl(inet_addr(info.ip_address));
#else
    const char *e = getenv("NESNET_LOCAL_IP");
    uint32_t ip;
    return (e && parse_ip(e, &ip)) ? ip : 0x7F000001u;
#endif
}

/* Un datagrama UDP y la primera respuesta (en resp). Devuelve los bytes o -1. Sigue atendiendo al sistema (pump). */
static int upnp_udp_ask(uint32_t ip, int port, const char *req, int len, char *resp, int cap, int ms)
{
    struct sockaddr_in s;
    struct timeval tv;
    uint32_t t0;
    int fd, n = -1;
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    tv.tv_sec = 0; tv.tv_usec = 100000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    sa_fill(&s, ip, port);
    if (sendto(fd, req, (size_t)len, 0, (struct sockaddr *)&s, sizeof s) == len) {
        t0 = now_ms();
        for (;;) {
            socklen_t sl = sizeof s;
            int r = (int)recvfrom(fd, resp, (size_t)cap, 0, (struct sockaddr *)&s, &sl);
            if (r > 0) { n = r; break; }
            if ((int)(now_ms() - t0) >= ms) break;
            pump();
            if (!g_running) break;
            sleep_ms(2);
        }
    }
    closesocket(fd);
    return n;
}

/* Pide por HTTP/TCP y deja la respuesta (terminada en 0) en g_ubuf. Devuelve los bytes o -1. */
static int upnp_http(uint32_t ip, int port, const char *req, int ms)
{
    int fd, len = 0, n;
    fd = tcp_connect(ip, port, ms);
    if (fd < 0) return -1;
    if (send(fd, req, (int)strlen(req), 0) <= 0) { closesocket(fd); return -1; }
    while (len < UPNP_BUF - 1 && fd_wait(fd, POLLIN, ms) > 0) {
        n = (int)recv(fd, g_ubuf + len, UPNP_BUF - 1 - len, 0);
        if (n <= 0) break;
        len += n;
    }
    closesocket(fd);
    g_ubuf[len] = 0;
    return len > 0 ? len : -1;
}

/* Texto entre <name> y </name> a partir de p; devuelve donde acaba o NULL */
static const char *x_tag(const char *p, const char *name, char *out, size_t cap)
{
    char open[64], close_[64];
    const char *s, *e;
    size_t n;
    snprintf(open, sizeof open, "<%s>", name);
    snprintf(close_, sizeof close_, "</%s>", name);
    s = strstr(p, open);
    if (!s) return NULL;
    e = strstr(s, close_);
    if (!e) return NULL;
    s += strlen(open);
    n = (size_t)(e - s) < cap - 1 ? (size_t)(e - s) : cap - 1;
    memcpy(out, s, n);
    out[n] = 0;
    return e;
}

/* "http://a.b.c.d[:puerto]/ruta" */
static int x_url(const char *url, uint32_t *ip, int *port, char *path, size_t cap)
{
    unsigned a, b, c, d, pt = 80;
    const char *slash;
    if (strncmp(url, "http://", 7) != 0 || sscanf(url + 7, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return 0;
    if (a > 255 || b > 255 || c > 255 || d > 255) return 0;
    slash = strchr(url + 7, '/');
    sscanf(url + 7, "%*[0-9.]:%u", &pt);
    *ip = (a << 24) | (b << 16) | (c << 8) | d;
    *port = (int)pt;
    snprintf(path, cap, "%s", slash ? slash : "/");
    return 1;
}

static int ci_prefix(const char *s, const char *pre)
{
    for (; *pre; s++, pre++) {
        char x = *s, y = *pre;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
    }
    return 1;
}

/* Busca el router (SSDP), lee su descripcion y guarda la URL de control. 1 = encontrado */
static int upnp_discover(void)
{
    static const char search[] =
        "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 2\r\n"
        "ST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n\r\n";
    char url[192], path[160], req[360], type[96], ctl[160];
    uint32_t dip = 0;
    int dport = 0, n;
    const char *p;
    url[0] = 0;
#ifdef NESNET_HOST
    if (getenv("NESNET_UPNP_URL")) snprintf(url, sizeof url, "%s", getenv("NESNET_UPNP_URL"));
#endif
    if (!url[0]) {
        n = upnp_udp_ask(0xEFFFFFFAu, 1900, search, (int)sizeof search - 1, g_ubuf, UPNP_BUF - 1, 2000);
        if (n <= 0) { logf_("upnp: SSDP sin respuesta en 2 s (el router no tiene UPnP o lo bloquea)"); return 0; }
        g_ubuf[n] = 0;
        p = g_ubuf;
        while (p && !ci_prefix(p, "location:")) { p = strchr(p, '\n'); p = p ? p + 1 : NULL; }
        if (!p || sscanf(p + 9, " %191s", url) != 1) { logf_("upnp: la respuesta SSDP no trae LOCATION"); return 0; }
    }
    if (!x_url(url, &dip, &dport, path, sizeof path)) { logf_("upnp: URL de descripcion no valida: %s", url); return 0; }
    snprintf(req, sizeof req, "GET %s HTTP/1.0\r\nHost: %u.%u.%u.%u:%d\r\nConnection: close\r\n\r\n", path, IP4(dip), dport);
    if (upnp_http(dip, dport, req, 3000) <= 0) { logf_("upnp: no pude leer la descripcion del router (%s)", url); return 0; }
    for (p = g_ubuf; (p = x_tag(p, "serviceType", type, sizeof type)) != NULL;) {
        if ((strstr(type, "WANIPConnection") || strstr(type, "WANPPPConnection")) && x_tag(p, "controlURL", ctl, sizeof ctl)) {
            snprintf(g_ctl_svc, sizeof g_ctl_svc, "%s", type);
            g_ctl_ip = dip; g_ctl_port = dport;
            if (ctl[0] == '/') { snprintf(g_ctl_path, sizeof g_ctl_path, "%s", ctl); return 1; }
            if (!strncmp(ctl, "http://", 7)) return x_url(ctl, &g_ctl_ip, &g_ctl_port, g_ctl_path, sizeof g_ctl_path);
            snprintf(g_ctl_path, sizeof g_ctl_path, "/%s", ctl);
            return 1;
        }
    }
    logf_("upnp: el router no ofrece WANIPConnection/WANPPPConnection");
    return 0;
}

/* Una llamada SOAP al router: estado HTTP (o -1); respuesta en g_ubuf; error UPnP en *err */
static int upnp_soap(const char *action, const char *args, int *err)
{
    static char body[1024], req[1792];
    char code[16], status[8];
    snprintf(body, sizeof body,
             "<?xml version=\"1.0\"?>\r\n<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
             "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:%s xmlns:u=\"%s\">%s</u:%s>"
             "</s:Body></s:Envelope>\r\n", action, g_ctl_svc, args, action);
    snprintf(req, sizeof req,
             "POST %s HTTP/1.0\r\nHost: %u.%u.%u.%u:%d\r\nContent-Type: text/xml; charset=\"utf-8\"\r\n"
             "Content-Length: %d\r\nSOAPAction: \"%s#%s\"\r\nConnection: close\r\n\r\n%s",
             g_ctl_path, IP4(g_ctl_ip), g_ctl_port, (int)strlen(body), g_ctl_svc, action, body);
    *err = 0;
    if (upnp_http(g_ctl_ip, g_ctl_port, req, 3000) <= 0 || sscanf(g_ubuf, "HTTP/%*s %7s", status) != 1) return -1;
    if (x_tag(g_ubuf, "errorCode", code, sizeof code)) *err = atoi(code);
    return atoi(status);
}

/* Abre el puerto TCP en el router hacia esta consola y lee la IP del router */
static void upnp_open(int port, Upnp *u)
{
    char args[640], ip[20], value[40];
    unsigned a, b, c, d;
    int status, err = 0, lease = 7200;

    memset(u, 0, sizeof *u);
    u->local_ip = local_ip_get();
    logf_("upnp: IP local de la consola = %u.%u.%u.%u", IP4(u->local_ip));
    if (!upnp_discover()) return;
    u->router = 1;
    logf_("upnp: router en %u.%u.%u.%u:%d servicio=%s", IP4(g_ctl_ip), g_ctl_port, g_ctl_svc);
    if (upnp_soap("GetExternalIPAddress", "", &err) == 200 && x_tag(g_ubuf, "NewExternalIPAddress", value, sizeof value) &&
        sscanf(value, "%u.%u.%u.%u", &a, &b, &c, &d) == 4 && a < 256 && b < 256 && c < 256 && d < 256) {
        u->public_ip = (a << 24) | (b << 16) | (c << 8) | d;
        logf_("upnp: IP WAN del router = %u.%u.%u.%u%s", IP4(u->public_ip), ip_privada(u->public_ip) ? "  (PRIVADA: CGNAT o doble NAT)" : "");
    } else {
        logf_("upnp: el router no dio su IP WAN (error=%d)", err);
    }
    if (!u->local_ip) { logf_("upnp: no conozco la IP local, no abro el puerto"); return; }
    snprintf(ip, sizeof ip, "%u.%u.%u.%u", IP4(u->local_ip));
    for (;;) {
        snprintf(args, sizeof args,
                 "<NewRemoteHost></NewRemoteHost><NewExternalPort>%d</NewExternalPort><NewProtocol>TCP</NewProtocol>"
                 "<NewInternalPort>%d</NewInternalPort><NewInternalClient>%s</NewInternalClient><NewEnabled>1</NewEnabled>"
                 "<NewPortMappingDescription>MegaGenesis</NewPortMappingDescription><NewLeaseDuration>%d</NewLeaseDuration>",
                 port, port, ip, lease);
        status = upnp_soap("AddPortMapping", args, &err);
        if (err == 725 && lease != 0) { lease = 0; continue; }      /* el router solo acepta reglas permanentes */
        break;
    }
    u->http = status; u->error = err;
    if (status == 200) {
        u->opened = 1; g_upnp_added = 1; g_upnp_port = port;
    } else if (err == 718) {
        /* ya existia una regla: sirve si lleva a esta consola */
        snprintf(args, sizeof args,
                 "<NewRemoteHost></NewRemoteHost><NewExternalPort>%d</NewExternalPort><NewProtocol>TCP</NewProtocol>", port);
        u->opened = upnp_soap("GetSpecificPortMappingEntry", args, &err) == 200 &&
                    x_tag(g_ubuf, "NewInternalClient", value, sizeof value) && !strcmp(value, ip);
    }
    logf_("upnp: AddPortMapping TCP %d -> %s: http=%d error=%d abierto=%d", port, ip, status, u->error, u->opened);
}

/* Quita la regla que puso upnp_open (si puso alguna) */
static void upnp_close(void)
{
    char args[256];
    int err = 0;
    if (!g_upnp_added) return;
    g_upnp_added = 0;
    snprintf(args, sizeof args,
             "<NewRemoteHost></NewRemoteHost><NewExternalPort>%d</NewExternalPort><NewProtocol>TCP</NewProtocol>", g_upnp_port);
    upnp_soap("DeletePortMapping", args, &err);
    logf_("upnp: regla del puerto %d quitada del router (error=%d)", g_upnp_port, err);
}

/* v1.9.1: Codigo = IP publica del host como numero, en decimal de 10 digitos (con ceros a la izquierda).
 * El puerto ya NO viaja en el codigo: los dos usan el de config.txt (7777 por defecto). */
static void code_encode(uint32_t ip, int port, char *out)
{
    uint32_t v = ip;
    int i;
    (void)port;
    for (i = 9; i >= 0; i--) { out[i] = (char)('0' + (int)(v % 10)); v /= 10; }
    out[10] = 0;
}

static int code_decode(const char *code, uint32_t *ip, int *port)
{
    uint64_t v = 0;
    int i, n = 0;
    for (i = 0; code[i]; i++) {
        if (code[i] < '0' || code[i] > '9') continue;     /* ignora espacios y guiones */
        v = v * 10 + (uint64_t)(code[i] - '0');
        n++;
        if (n > 10) return 0;
    }
    if (n != 10 || v >= (1ULL << 32)) return 0;
    *ip = (uint32_t)v;
    *port = g_cfg.port;
    return *port > 0 && *ip != 0;
}

/* "1234567890" -> "123 456 7890" (solo para mostrarlo en pantalla) */
static void code_pretty(const char *code, char *out)
{
    int i, k = 0;
    for (i = 0; code[i] && i < 10; i++) {
        if (i == 3 || i == 6) out[k++] = ' ';
        out[k++] = code[i];
    }
    out[k] = 0;
}

/* ------------------------------------------------------------------ */
/* Handshake                                                           */
/* ------------------------------------------------------------------ */
static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static int clamp_i(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }



/* v1.8: COPIA de handshake_host / handshake_client para el modo de 4 (protocolo PROTO_VER4). Misma logica. */
static int handshake_host4(int *outD)
{
    Msg m;
    uint32_t rtt[5];
    int i, D, r;

    r = net_recv(&m, 10000);
    if (r <= 0 || m.type != M_HELLO) { g_err = "EL AMIGO NO RESPONDIO"; return 0; }
    if (m.frame != (uint32_t)g_proto) {
        memset(&m, 0, sizeof m); m.type = M_REJECT; m.v1 = 1; net_send(&m);
        g_err = "AMIGO EN OTRO MODO O VERSION DISTINTA"; return 0;
    }
    if (m.v1 != g_romcrc) {
        memset(&m, 0, sizeof m); m.type = M_REJECT; m.v1 = 2; net_send(&m);
        g_err = "ROM DISTINTA A LA DEL AMIGO"; return 0;
    }
    memset(&m, 0, sizeof m); m.type = M_HELLO; m.frame = (uint32_t)g_proto; m.v1 = g_romcrc;
    if (!net_send(&m)) { g_err = "SE CORTO LA CONEXION"; return 0; }

    for (i = 0; i < 5; i++) {
        uint32_t t0 = now_ms();
        memset(&m, 0, sizeof m); m.type = M_PING; m.v1 = (uint32_t)i;
        if (!net_send(&m)) { g_err = "SE CORTO LA CONEXION"; return 0; }
        r = net_recv(&m, 5000);
        if (r <= 0 || m.type != M_PONG || m.v1 != (uint32_t)i) { g_err = "FALLO LA MEDICION DE LATENCIA"; return 0; }
        rtt[i] = now_ms() - t0;
    }
    qsort(rtt, 5, sizeof rtt[0], cmp_u32);
    D = g_cfg.delay > 0 ? g_cfg.delay : clamp_i((int)((rtt[2] / 2 + 16) / 17) + 2, 3, 12);
    logf_("RTT mediana %u ms -> delay %d frames", (unsigned)rtt[2], D);

    memset(&m, 0, sizeof m); m.type = M_CFG; m.v1 = (uint32_t)D; m.v2 = rtt[2]; m.v3 = (uint32_t)g_adapter;
    if (!net_send(&m)) { g_err = "SE CORTO LA CONEXION"; return 0; }
    memset(&m, 0, sizeof m); m.type = M_START;
    if (!net_send(&m)) { g_err = "SE CORTO LA CONEXION"; return 0; }
    *outD = D;
    return 1;
}

static int handshake_client4(int *outD)
{
    Msg m;
    int r, D = 0, haveD = 0;
    uint32_t t0;

    memset(&m, 0, sizeof m); m.type = M_HELLO; m.frame = (uint32_t)g_proto; m.v1 = g_romcrc;
    if (!net_send(&m)) { g_err = "SE CORTO LA CONEXION"; return 0; }
    r = net_recv(&m, 10000);
    if (r <= 0) { g_err = "EL HOST NO RESPONDIO"; return 0; }
    if (m.type == M_REJECT) { g_err = (m.v1 == 2) ? "ROM DISTINTA A LA DEL HOST" : "ESA SALA NO ES DE MEGAGENESIS (O VERSION DISTINTA)"; return 0; }
    if (m.type != M_HELLO) { g_err = "RESPUESTA INVALIDA DEL HOST"; return 0; }

    t0 = now_ms();
    while (now_ms() - t0 < 20000) {
        r = net_recv(&m, 2000);
        if (r < 0) { g_err = "SE CORTO LA CONEXION"; return 0; }
        if (r == 0) continue;
        if (m.type == M_PING) {
            Msg p; memset(&p, 0, sizeof p); p.type = M_PONG; p.v1 = m.v1;
            if (!net_send(&p)) { g_err = "SE CORTO LA CONEXION"; return 0; }
        } else if (m.type == M_CFG) {
            D = (int)m.v1; haveD = 1;
            g_adapter = clamp_i((int)m.v3, 0, 2);
        } else if (m.type == M_START && haveD) {
            *outD = clamp_i(D, 1, 20);
            return 1;
        }
    }
    g_err = "TIEMPO AGOTADO EN EL INICIO";
    return 0;
}

/* ------------------------------------------------------------------ */
/* Bucle de partida                                                    */
/* ------------------------------------------------------------------ */
static uint32_t g_run_hash, g_frames_done;
static uint32_t g_maxframes;              /* 0 = sin limite (solo la version de pruebas lo usa) */
static int      g_desyncs;
static uint32_t g_first_desync;


/* v1.7: mini menu de salida (se abre con R2). Devuelve 1 si confirma salir (X), 0 si sigue jugando (O).
 * Dibuja encima de la imagen del juego y la restaura al cerrar. */
static uint32_t g_fb_save[SCR_W * SCR_H];

static int exit_menu(int online) __attribute__((unused));
static int exit_menu(int online)
{
    int r = -1, x, y;
    memcpy(g_fb_save, g_fb, sizeof g_fb);
    g_stage = "menu-salir";
    ui_prime();
    while (g_running && r < 0) {
        uint16_t e;
        pump();
        e = ui_edges();
        if (e & UI_OK) r = 1;
        else if (e & UI_CANCEL) r = 0;
        for (y = 76; y < 164; y++)
            for (x = 20; x < 236; x++)
                g_fb[y * SCR_W + x] = (y < 78 || y >= 162 || x < 22 || x >= 234) ? 0xFFFFFFFF : 0xFF101838;
        ui_center(90, "SALIR DE LA PARTIDA?", 1, 0xFFFFFFFF);
        ui_center(116, "X: SI      O: NO", 1, 0xFFFFD040);
        if (online) ui_center(138, "TERMINA LA PARTIDA PARA LOS DOS", 1, 0xFFFFC040);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    memcpy(g_fb, g_fb_save, sizeof g_fb);
    g_stage = "juego";
    return r == 1;
}

/* v0.3.5: JUEGO LOCAL, adaptador por juego. Archivo USRDIR/adaptador/<CRC32 de la ROM>.<n> (n = 1: 4-Way Play, n = 2: Team Player;
 * sin archivo = ninguno, 2 mandos normales y J-Cart). Solo vale en el juego local; el online (1 vs 1 y 2 vs 2) no mira estos archivos. */
static const char *const ladp_names[3] = { "NINGUNO", "4-WAY (EA)", "TEAM PLAYER" };
static void ladp_path(char *out, size_t cap, int n) { snprintf(out, cap, "%s/adaptador/%08X.%d", g_dir, (unsigned)g_romcrc, n); }
static int ladp_get(void)
{
    char p[420];
    int n;
    for (n = 1; n <= 2; n++) {
        FILE *f;
        ladp_path(p, sizeof p, n);
        f = fopen(p, "rb");
        if (f) { fclose(f); return n; }
    }
    return 0;
}
static void ladp_set(int v)
{
    char p[420], d[420];
    int n;
    snprintf(d, sizeof d, "%s/adaptador", g_dir);
    mkdir(d, 0777);
    for (n = 1; n <= 2; n++) { ladp_path(p, sizeof p, n); remove(p); }
    if (v >= 1 && v <= 2) { FILE *f; ladp_path(p, sizeof p, v); f = fopen(p, "wb"); if (f) { fputs("1\n", f); fclose(f); } }
}
/* mandos 3 y 4 del juego local (puertos 3 y 4 de la PS3): para el 4-Way Play, el Team Player y los juegos J-Cart */
static void local_bits_34(uint16_t *a, uint16_t *b, uint32_t frame)
{
#ifdef NESNET_HOST
    *a = script_input(2, frame); *b = script_input(3, frame);
#else
    (void)frame;
    *a = pad_nes_bits(2); *b = pad_nes_bits(3);
#endif
}

enum { MK_CONT, MK_SAVE, MK_LOAD, MK_RESET, MK_EXIT, MK_CHEATS, MK_GAME, MK_PADS, MK_ADP };
static int g_pads_menu = -1;       /* v0.3.9: -1 = la fila "2 EN MANDO 1" no se ofrece; 0/1 = estado que se muestra (solo el host, 1 vs 1 online) */
static int  g_cht_applied;              /* v0.3.5: 1 = hay trucos puestos en el nucleo */
static void cheats_session_start(void);
static void cheats_menu(char *note, size_t cap);

/* ---- v0.3.0: menu en partida (R3) a 1280x720: el cuadro del juego queda atenuado al fondo ---- */
static void hr_alt_build(void)
{
    static int cm[960];
    int x, y;
    memcpy(g_hr_alt, g_hr_sky, sizeof g_hr_alt);
    for (x = 0; x < 960; x++) cm[x] = g_vx + x * g_vw / 960;
    for (y = 0; y < HR_H; y++) {
        const uint32_t *src = g_fb_save + (g_vy + y * g_vh / HR_H) * SCR_W;
        uint32_t *d = &g_hr_alt[y * HR_W + 160];
        for (x = 0; x < 960; x++) {
            uint32_t p = src[cm[x]];
            d[x] = 0xFF000000u | ((((p >> 16) & 255) * 105 / 255) << 16) | ((((p >> 8) & 255) * 105 / 255) << 8) | (((p & 255) * 105 / 255));
        }
    }
}

static void hr_solo_draw(const int *kinds, int nk, int sel, int confirm, int online, const char *note, const int *ex)
{
    int i;
    memcpy(g_hr, g_hr_alt, sizeof g_hr);
    g_hr_on = 1;
    if (confirm >= 0) {
        char t[64];
        const char *b = NULL, *c = NULL;
        uint32_t bc = HC_DIM, cc = HC_DIM;
        if (confirm == MK_RESET) {
            snprintf(t, sizeof t, "¿Reiniciar el juego?");
            if (online) { b = "Se reinicia para los dos"; bc = HC_WARN; } else b = "Lo guardado no se borra";
        } else if (confirm == MK_EXIT) {
            snprintf(t, sizeof t, "¿Salir de la partida?");
            if (online) { b = "Termina la partida para los dos"; bc = HC_WARN; }
        } else if (confirm == MK_ADP) {
            if (g_ladp_pend == 0) snprintf(t, sizeof t, "¿Quitar el adaptador?");
            else snprintf(t, sizeof t, "¿Usar %s?", ladp_names[g_ladp_pend]);
            b = "Se reinicia el juego"; bc = HC_WARN;
            c = "Lo guardado no se borra"; cc = HC_DIM;
        } else if (confirm == MK_SAVE) {
            snprintf(t, sizeof t, "¿Sobrescribir la ranura %d?", g_state_slot + 1);
        } else {
            snprintf(t, sizeof t, "¿Cargar la ranura %d?", g_state_slot + 1);
            b = online ? "Se pierde lo que llevan los dos" : "Se pierde lo que llevas"; bc = HC_WARN;
            if (online) { c = "Se envía al amigo (tarda unos segundos)"; cc = HC_DIM; }
        }
        hr_card(380, 220, 520, 240, 26, 0);
        hr_text(HF_OB19, 640, 290, t, HC_WHITE, "cm", 0);
        if (b) hr_text(HF_MS17, 640, 346, b, bc, "cm", 0);
        if (c) hr_text(HF_MS15, 640, 382, c, cc, "cm", 0);
        {
            HrBtn bt[2] = { { 0, "SÍ" }, { 1, "NO" } };
            hr_btns(bt, 2, NULL);
        }
        return;
    }
    {
        int big = nk > 6;                                         /* v0.3.9: con 7 filas (host online 1 vs 1) se aprietan para que quepan */
        int stp = big ? 48 : nk > 5 ? 58 : 66, y0 = big ? 64 : nk > 5 ? 100 : 130, rh = big ? 44 : 54;     /* v0.3.5: con 6 opciones (TRUCOS) todo sube un poco */
        int h = 104 + (nk - 1) * stp + rh + 50, ty;
        hr_card(430, y0, 420, h, 26, 0);
        hr_text(HF_H1, 640, y0 + 46, "MENÚ", HC_SIL, "cm", 0);
        hr_line(520, y0 + 76, 760, y0 + 76, 3, HC_CY);
        for (i = 0; i < nk; i++) {
            char l[48];
            int y = y0 + 104 + i * stp;
            switch (kinds[i]) {
            case MK_CONT:  snprintf(l, sizeof l, "CONTINUAR"); break;
            case MK_SAVE:  snprintf(l, sizeof l, "GUARDAR ESTADO"); break;
            case MK_LOAD:  snprintf(l, sizeof l, "CARGAR ESTADO%s", ex[g_state_slot] ? "" : " (vacía)"); break;
            case MK_RESET: snprintf(l, sizeof l, "REINICIAR EL JUEGO"); break;
            case MK_CHEATS: snprintf(l, sizeof l, "TRUCOS"); break;
            case MK_GAME:  snprintf(l, sizeof l, "CAMBIAR DE JUEGO"); break;
            case MK_PADS:  snprintf(l, sizeof l, "2 EN MANDO 1: %s", g_pads_menu ? "SÍ" : "NO"); break;
            case MK_ADP:   if (i == sel) snprintf(l, sizeof l, "ADAPTADOR: < %s >", ladp_names[g_ladp_pend]); else snprintf(l, sizeof l, "ADAPTADOR: %s", ladp_names[g_ladp_pend]); break;
            default:       snprintf(l, sizeof l, "SALIR DE LA PARTIDA"); break;
            }
            hr_card(466, y, 348, rh, 12, i == sel);
            hr_text(i == sel ? HF_OB17 : HF_OM16, 640, y + rh / 2, l, i == sel ? HC_WHITE : HC_SIL, "cm", 0);
        }
        ty = y0 + 104 + (nk - 1) * stp + rh + 28;
        if (note) hr_text(HF_MS15, 640, ty, note, HC_WARN, "cm", 0);
        else if (kinds[sel] == MK_SAVE || kinds[sel] == MK_LOAD) {
            char l[48];
            snprintf(l, sizeof l, "RANURA  %d / %d   (IZQ / DER)", g_state_slot + 1, STATE_SLOTS);
            hr_text(HF_OM13, 640, ty, l, HC_CY, "cm", 0);
        } else if (kinds[sel] == MK_PADS) hr_text(HF_MS14, 640, ty, "Los dos mandos juegan como mando 1 (turnarse)", HC_CY, "cm", 0);
        else if (kinds[sel] == MK_ADP) hr_text(HF_MS14, 640, ty, g_ladp_pend == g_ladp ? "IZQ / DER: elegir adaptador" : "X: aplicar (reinicia el juego)", HC_CY, "cm", 0);
        else if (kinds[sel] == MK_GAME) hr_text(HF_MS14, 640, ty, "Elige otro juego: cambia para los dos", HC_CY, "cm", 0);
        else if (online) hr_text(HF_MS14, 640, ty, "Reiniciar y salir valen para los dos", HC_DIM, "cm", 0);
    }
    {
        HrBtn bt[2] = { { 0, "ACEPTAR" }, { 1, "CERRAR MENÚ" } };
        hr_btns(bt, 2, NULL);
    }
}


/* v1.9.1: menu de R2.
 *   SOLO:   CONTINUAR / GUARDAR ESTADO / CARGAR ESTADO / REINICIAR EL JUEGO / SALIR DE LA PARTIDA
 *   ONLINE: CONTINUAR / REINICIAR EL JUEGO / SALIR DE LA PARTIDA (reiniciar y salir valen para los dos; sin estados)
 * Reiniciar, salir, cargar y sobreescribir piden confirmar con X.
 * Devuelve 0 = seguir jugando, 1 = salir, 2 = reiniciar, 10+n = guardar en la ranura n, 20+n = cargar la ranura n (n = 0..2). */
/* v0.3.2: al cerrar el menu R3 (p. ej. la X de "si, cargar estado"), los BOTONES que sigan apretados no llegan al juego hasta
 * soltarlos (si no, el personaje salta al volver). Las flechas no se bloquean. Es solo entrada local: la red no cambia. */
static uint16_t g_swallow[2];
static int      g_swallow_arm;             /* bit 0 = mando 1, bit 1 = mando 2: armar en la proxima lectura */
static uint16_t swallow_filter(int port, uint16_t b)
{
    int p = port ? 1 : 0;
    if (g_swallow_arm & (1 << p)) { g_swallow[p] = (uint16_t)(b & ~(NB_UP | NB_DOWN | NB_LEFT | NB_RIGHT)); g_swallow_arm &= ~(1 << p); }
    g_swallow[p] &= b;
    return (uint16_t)(b & ~g_swallow[p]);
}

static int solo_menu_inner(int online, int host_states);
static int solo_menu(int online, int host_states)
{
    int r = solo_menu_inner(online, host_states);
    g_swallow_arm = 3;                      /* v0.3.2: al cerrar el menu, los botones que sigan apretados no llegan al juego */
    return r;
}
static int solo_menu_inner(int online, int host_states)
{
    int kinds[9], nk = 0, sel = 0, r = -1, confirm = -1, x, y, i;
    char cnote[64];
    int st = !online || host_states;          /* v0.2.7: online, solo el HOST ve guardar/cargar estado */
    uint32_t ka = now_ms();
    int ex[STATE_SLOTS];
    const char *note = NULL;
    kinds[nk++] = MK_CONT;
    if (st) { kinds[nk++] = MK_SAVE; kinds[nk++] = MK_LOAD; }
    if (!online && hr_usable()) kinds[nk++] = MK_CHEATS;     /* v0.3.5: trucos solo en SOLO (y con los menus nuevos) */
    if (!online) { kinds[nk++] = MK_ADP; g_ladp_pend = g_ladp; }   /* v0.3.5: ADAPTADOR, solo en el juego local */
    if (online && host_states) kinds[nk++] = MK_GAME;          /* v0.3.9: cambiar de juego (solo el host, 1 vs 1 y 2 vs 2) */
    if (online && host_states && g_pads_menu >= 0) kinds[nk++] = MK_PADS;   /* v0.3.9: 2 EN MANDO 1 (solo el host, solo 1 vs 1) */
    kinds[nk++] = MK_RESET; kinds[nk++] = MK_EXIT;
    for (i = 0; i < STATE_SLOTS; i++) ex[i] = st ? state_exists(i) : 0;
    memcpy(g_fb_save, g_fb, sizeof g_fb);
    if (hr_usable()) hr_alt_build();
    g_stage = "menu-solo";
    ui_prime();
    while (g_running && r < 0) {
        uint16_t e;
        int k;
        pump();
        if (online && g_net >= 0 && (uint32_t)(now_ms() - ka) >= 2000) {
            /* v0.2.7: con el menu abierto el otro lado esperaria mi entrada; un "sigo aqui" cada 2 s evita que se rinda a los 15 s */
            Msg kp;
            memset(&kp, 0, sizeof kp);
            kp.type = M_PING;
            net_send(&kp);
            ka = now_ms();
        }
        e = ui_edges();
        if (confirm >= 0) {
            if (e & UI_OK) {
                if (confirm == MK_RESET) r = 2;
                else if (confirm == MK_EXIT) r = 1;
                else if (confirm == MK_ADP) r = 30 + g_ladp_pend;
                else if (confirm == MK_SAVE) r = 10 + g_state_slot;
                else r = 20 + g_state_slot;
            } else if (e & UI_CANCEL) confirm = -1;
        } else {
            if (e & UI_UP)   { sel = (sel + nk - 1) % nk; note = NULL; }
            if (e & UI_DOWN) { sel = (sel + 1) % nk; note = NULL; }
            k = kinds[sel];
            if (k == MK_ADP && (e & (UI_LEFT | UI_RIGHT))) {
                g_ladp_pend = (g_ladp_pend + ((e & UI_RIGHT) ? 1 : 2)) % 3;
                note = NULL;
            }
            if ((k == MK_SAVE || k == MK_LOAD) && (e & (UI_LEFT | UI_RIGHT))) {
                g_state_slot = (g_state_slot + ((e & UI_RIGHT) ? 1 : STATE_SLOTS - 1)) % STATE_SLOTS;
                note = NULL;
            }
            if (e & UI_CANCEL) r = 0;
            else if (e & (UI_OK | UI_START)) {
                if (k == MK_CONT) r = 0;
                else if (k == MK_CHEATS) { cheats_menu(cnote, sizeof cnote); note = cnote[0] ? cnote : NULL; ui_prime(); }
                else if (k == MK_SAVE) { if (ex[g_state_slot]) confirm = MK_SAVE; else r = 10 + g_state_slot; }
                else if (k == MK_LOAD) { if (ex[g_state_slot]) confirm = MK_LOAD; else note = "ESA RANURA ESTA VACIA"; }
                else if (k == MK_GAME) r = 3;
                else if (k == MK_ADP) { if (g_ladp_pend == g_ladp) note = "ESE ADAPTADOR YA ESTA ACTIVO"; else confirm = MK_ADP; }
                else if (k == MK_PADS) r = 4;
                else confirm = k;
            }
        }
if (hr_usable()) {
            hr_solo_draw(kinds, nk, sel, confirm, online, note, ex);
        } else {
                for (y = 46; y < 198; y++)
            for (x = 20; x < 236; x++)
                g_fb[y * SCR_W + x] = (y < 48 || y >= 196 || x < 22 || x >= 234) ? 0xFFFFFFFF : 0xFF101838;
        if (confirm >= 0) {
            char l[40];
            if (confirm == MK_RESET) {
                ui_center(88, "REINICIAR EL JUEGO?", 1, 0xFFFFFFFF);
                ui_center(108, online ? "SE REINICIA PARA LOS DOS" : "LO GUARDADO NO SE BORRA", 1, online ? 0xFFFFC040 : 0xFFC0C0FF);
            } else if (confirm == MK_EXIT) {
                ui_center(88, "SALIR DE LA PARTIDA?", 1, 0xFFFFFFFF);
                if (online) ui_center(108, "TERMINA LA PARTIDA PARA LOS DOS", 1, 0xFFFFC040);
            } else if (confirm == MK_ADP) {
                snprintf(l, sizeof l, "USAR %s?", ladp_names[g_ladp_pend]);
                ui_center(88, l, 1, 0xFFFFFFFF);
                ui_center(108, "SE REINICIA EL JUEGO", 1, 0xFFFFC040);
                ui_center(120, "LO GUARDADO NO SE BORRA", 1, 0xFFC0C0FF);
            } else if (confirm == MK_SAVE) {
                snprintf(l, sizeof l, "SOBREESCRIBIR LA RANURA %d?", g_state_slot + 1);
                ui_center(88, l, 1, 0xFFFFFFFF);
            } else {
                snprintf(l, sizeof l, "CARGAR LA RANURA %d?", g_state_slot + 1);
                ui_center(88, l, 1, 0xFFFFFFFF);
                ui_center(108, online ? "SE PIERDE LO QUE LLEVAN LOS DOS" : "SE PIERDE LO QUE LLEVAS", 1, 0xFFFFC040);
                if (online) ui_center(120, "SE ENVIA AL AMIGO (TARDA UNOS SEGUNDOS)", 1, 0xFFC0C0FF);
            }
            ui_center(136, "X: SI      O: NO", 1, 0xFFFFD040);
        } else {
            ui_center(56, "MENU", 1, 0xFFFFD040);
            for (i = 0; i < nk; i++) {
                char l[48];
                switch (kinds[i]) {
                case MK_CONT:  snprintf(l, sizeof l, "%s", "CONTINUAR"); break;
                case MK_SAVE:  snprintf(l, sizeof l, "GUARDAR ESTADO < %d >", g_state_slot + 1); break;
                case MK_LOAD:  snprintf(l, sizeof l, "CARGAR ESTADO < %d >%s", g_state_slot + 1, ex[g_state_slot] ? "" : " (VACIA)"); break;
                case MK_RESET: snprintf(l, sizeof l, "%s", "REINICIAR EL JUEGO"); break;
                case MK_CHEATS: snprintf(l, sizeof l, "%s", "TRUCOS"); break;
                case MK_GAME:  snprintf(l, sizeof l, "%s", "CAMBIAR DE JUEGO"); break;
                case MK_PADS:  snprintf(l, sizeof l, "2 EN MANDO 1: %s", g_pads_menu ? "SI" : "NO"); break;
                case MK_ADP:   snprintf(l, sizeof l, "ADAPTADOR: %s", ladp_names[g_ladp_pend]); break;
                default:       snprintf(l, sizeof l, "%s", "SALIR DE LA PARTIDA"); break;
                }
                {
                    char l2[56];
                    snprintf(l2, sizeof l2, "%s %s", i == sel ? ">" : " ", l);
                    ui_center((nk > 6 ? 68 : 76) + i * (nk > 6 ? 13 : 16), l2, 1, i == sel ? 0xFFFFFFFF : 0xFF8080A0);
                }
            }
            if (note) ui_center(158, note, 1, 0xFFFFC040);
            ui_center(172, "ARRIBA/ABAJO + X   O: SEGUIR", 1, 0xFF8080A0);
            if (kinds[sel] == MK_SAVE || kinds[sel] == MK_LOAD) ui_center(184, "IZQ/DER: CAMBIAR DE RANURA", 1, 0xFF8080A0);
            else if (kinds[sel] == MK_PADS) ui_center(184, "LOS DOS MANDOS JUEGAN COMO MANDO 1", 1, 0xFF8080A0);
            else if (kinds[sel] == MK_ADP) ui_center(184, "IZQ/DER: ELEGIR  X: APLICAR (REINICIA)", 1, 0xFF8080A0);
            else if (kinds[sel] == MK_GAME) ui_center(184, "ELIGE OTRO JUEGO: CAMBIA PARA LOS DOS", 1, 0xFF8080A0);
            else if (online) ui_center(184, "REINICIAR Y SALIR: PARA LOS DOS", 1, 0xFF8080A0);
        }
}
                present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    memcpy(g_fb, g_fb_save, sizeof g_fb);
    g_stage = "juego";
    return r < 0 ? 0 : r;
}

/* role: 0 = host (P1), 1 = cliente (P2), -1 = local directo (2 mandos),
 *       -2 = referencia de pruebas: local con el mismo retraso D     */
/* v1.9: info de red en partida (solo dibujo; no toca la red). Mide cuanto tarda cada cuadro: si el juego tiene que
 * esperar al otro lado, el cuadro tarda mas de 24 ms (a 60 cuadros por segundo lo normal son 17 ms). */
static uint32_t g_ni_last, g_ni_t0, g_ni_n, g_ni_stall, g_ni_fps, g_ni_st;

static void netinfo_tick(void)
{
    uint32_t now = now_ms();
    if (g_ni_last && now - g_ni_last > 24 && now - g_ni_last < 1000) g_ni_stall++;   /* >1 s = menu abierto, no cuenta */
    g_ni_last = now;
    g_ni_n++;
    if (g_ni_t0 == 0 || now - g_ni_t0 >= 1000) {
        if (g_ni_t0) { g_ni_fps = g_ni_n; g_ni_st = g_ni_stall; }
        g_ni_n = 0; g_ni_stall = 0; g_ni_t0 = now;
    }
}

static int netinfo_show(uint32_t frame)
{
    if (g_desyncs) return 1;                 /* el aviso rojo de desync siempre sale */
    if (g_netinfo == 2) return 0;
    if (g_netinfo == 1) return 1;
    return frame < 300;                      /* por defecto: como siempre, los primeros ~5 s */
}

/* v1.9.1: reinicios sincronizados. Quien pide reiniciar manda M_RESET con frame = F (= su cuadro actual + D) ANTES de su
 * entrada de ese cuadro; por el orden del TCP el otro lado lo lee antes de poder pasar del cuadro F, asi los dos llaman a
 * retro_reset() justo antes de emular el cuadro F. Si piden los dos a la vez, cada reinicio tiene su propio F. */
#define RST_MAX 4
static void rst_add(uint32_t *rst, uint32_t f)
{
    int k;
    for (k = 0; k < RST_MAX; k++) if (rst[k] == f) return;
    for (k = 0; k < RST_MAX; k++) if (rst[k] == NO_FRAME) { rst[k] = f; return; }
}
static int rst_due(uint32_t *rst, uint32_t frame)
{
    int k, due = 0;
    for (k = 0; k < RST_MAX; k++) if (rst[k] == frame) { rst[k] = NO_FRAME; due = 1; }
    return due;
}
#ifdef NESNET_HOST
static uint32_t g_ref_reset[2] = { NO_FRAME, NO_FRAME };   /* pruebas: cuadros en que la referencia reinicia (NESNET_RESET_REF=a,b) */
#endif

/* ------------------------------------------------------------------ */
/* v0.3.9: CAMBIAR DE JUEGO en partida online (solo el HOST, 1 vs 1 y 2 vs 2). Mismo esquema que NesNet/Katari:            */
/* el host elige en el selector (sin cargar nada), pregunta al amigo por CRC32+tamano; si lo tiene, manda el corte S =      */
/* cuadro + D + 1 y los dos salen del bucle en ese mismo cuadro, intercambian marca de fin y cargan la ROM nueva.          */
/* ------------------------------------------------------------------ */
enum { GM_ASK = 1, GM_HAVE, GM_MISS, GM_GO, GM_MARK };
typedef struct {
    int      asked;      /* host: ya mando la pregunta y espera la respuesta */
    uint32_t asked_ms;   /* host: cuando la mando */
    int      have;       /* el que se une: ya contesto que si tiene la ROM */
    uint32_t go;         /* cuadro del corte (NO_FRAME = ninguno) */
    int      mark_rx;    /* ya llego la marca GM_MARK del otro lado */
} GameSw;
static GameSw   g_gsw;
static char     g_sw_name[ROM_NAMELEN];   /* ROM nueva: nombre del archivo en roms/ */
static uint32_t g_sw_crc, g_sw_size;
static int      g_sw_pending;             /* 1 = el bucle termino por un cambio de juego */
static char     g_pick_name[ROM_NAMELEN]; /* resultado de ui_rom_select(1) */
static uint32_t g_pick_crc, g_pick_size;
static void ui_show(const char *l1, const char *l2, const char *l3);
static int  ui_rom_select(int pick_only);

/* Busca en USRDIR/roms la ROM con ese CRC32 y tamano (los dos son de la ROM ya decodificada, sin cabecera de copiador ni zip) */
static int rom_find_crc(uint32_t crc, uint32_t size, char *name_out)
{
    int i;
    roms_scan();
    for (i = 0; i < g_nroms; i++) {
        uint8_t *b = NULL;
        size_t bs = 0;
        char rp[420];
        uint32_t c;
        if (g_roms[i].has_crc && g_roms[i].crc != crc) continue;
        snprintf(rp, sizeof rp, "%s/roms/%s", g_dir, g_roms[i].name);
        if (!read_rom_file(rp, &b, &bs, NULL, 0)) continue;
        c = snes_crc(b, bs);
        free(b);
        g_roms[i].crc = c; g_roms[i].has_crc = 1;
        if (c == crc && (uint32_t)bs == size) { snprintf(name_out, ROM_NAMELEN, "%s", g_roms[i].name); return 1; }
    }
    return 0;
}

/* Atiende un M_GAME que llega durante la partida. 0 = fallo al mandar la respuesta (se trata como conexion caida) */
static int gsw_on_msg(const Msg *m, int role, uint32_t frame, int D)
{
    Msg r;
    memset(&r, 0, sizeof r);
    r.type = M_GAME;
    if (role == 1 && m->a == GM_ASK) {
        char nm[ROM_NAMELEN];
        r.v1 = m->v1;
        if (g_gsw.go == NO_FRAME && rom_find_crc(m->v1, m->v2, nm)) {
            snprintf(g_sw_name, sizeof g_sw_name, "%s", nm);
            g_sw_crc = m->v1; g_sw_size = m->v2; g_gsw.have = 1;
            r.a = GM_HAVE;
            logf_("cambio de juego: tengo la ROM %s (crc32 %08X)", nm, (unsigned)m->v1);
        } else {
            r.a = GM_MISS;
            logf_("cambio de juego: NO tengo la ROM (crc32 %08X)", (unsigned)m->v1);
        }
        return net_send(&r);
    }
    if (role == 0 && m->a == GM_HAVE && g_gsw.asked && m->v1 == g_sw_crc) {
        uint32_t S = frame + (uint32_t)D + 1;
        g_gsw.asked = 0; g_gsw.go = S;
        r.a = GM_GO; r.frame = S; r.v1 = g_sw_crc;
        logf_("cambio de juego: el amigo tiene la ROM; los dos cambian a %s en el frame %u (ahora %u)", g_sw_name, (unsigned)S, (unsigned)frame);
        return net_send(&r);
    }
    if (role == 0 && m->a == GM_MISS && g_gsw.asked && m->v1 == g_sw_crc) {
        g_gsw.asked = 0;
        toast("TU AMIGO NO TIENE ESA ROM");
        logf_("cambio de juego: el amigo NO tiene la ROM %s", g_sw_name);
        return 1;
    }
    if (m->a == GM_MARK) { g_gsw.mark_rx = 1; return 1; }
    if (role == 1 && m->a == GM_GO && g_gsw.have && m->v1 == g_sw_crc) {
        g_gsw.have = 0; g_gsw.go = m->frame;
        logf_("cambio de juego: el host manda cambiar a %s en el frame %u (ahora %u)", g_sw_name, (unsigned)m->frame, (unsigned)frame);
        return 1;
    }
    return 1;
}

/* Host: abre el selector de juegos y, si elige uno distinto del actual, le pregunta al amigo. 0 = fallo al mandar */
static int gsw_ask_host(void)
{
    Msg q;
    if (g_gsw.asked || g_gsw.go != NO_FRAME) { toast("ESPERA: YA SE LE PREGUNTO"); return 1; }
    if (!ui_rom_select(1)) return 1;                              /* volvio sin elegir */
    if (g_pick_crc == g_romcrc) { toast("YA ESTAS CON ESE JUEGO"); return 1; }
    snprintf(g_sw_name, sizeof g_sw_name, "%s", g_pick_name);
    g_sw_crc = g_pick_crc; g_sw_size = g_pick_size;
    memset(&q, 0, sizeof q);
    q.type = M_GAME; q.a = GM_ASK; q.v1 = g_sw_crc; q.v2 = g_sw_size;
    g_gsw.asked = 1; g_gsw.asked_ms = now_ms();
    toast("PREGUNTANDO A TU AMIGO...");
    logf_("cambio de juego: pregunto por %s (%u bytes, crc32 %08X)", g_sw_name, (unsigned)g_sw_size, (unsigned)g_sw_crc);
    return net_send(&q);
}

/* Tras salir del bucle por un cambio de juego, en las DOS consolas: marca de fin, ROM nueva y comprobacion de CRC32 */
static int game_switch_apply(void)
{
    Msg m;
    uint32_t t0 = now_ms();
    int i;
    ui_show("CAMBIANDO DE JUEGO...", g_sw_name, NULL);
    memset(&m, 0, sizeof m); m.type = M_GAME; m.a = GM_MARK;
    if (!net_send(&m)) { g_err = "SE PERDIO LA CONEXION"; return 0; }
    while (!g_gsw.mark_rx) {
        int r = net_recv(&m, 100);
        if (r < 0) { g_err = "SE PERDIO LA CONEXION"; return 0; }
        if (r > 0) {
            if (m.type == M_GAME && m.a == GM_MARK) break;
            if (m.type == M_QUIT) { g_err = "EL AMIGO SALIO DE LA PARTIDA"; return 0; }
            continue;
        }
        if (!g_running) return 0;
        if (now_ms() - t0 > 15000) { g_err = "EL AMIGO NO RESPONDE (15 S)"; return 0; }
    }
    for (i = 0; i < g_nroms; i++) if (!strcmp(g_roms[i].name, g_sw_name)) break;
    if (i >= g_nroms) { roms_scan(); for (i = 0; i < g_nroms; i++) if (!strcmp(g_roms[i].name, g_sw_name)) break; }
    if (i >= g_nroms || !rom_load(i)) { g_err = "NO PUDE CARGAR LA ROM NUEVA"; return 0; }
    if (g_romcrc != g_sw_crc) { g_err = "LA ROM NO ES LA DEL AMIGO"; return 0; }
    snprintf(g_last_rom, sizeof g_last_rom, "%s", g_rom_name);
    opts_save();
    g_toast_n = 0;
    logf_("cambio de juego: listo, ROM nueva %s (crc32 %08X)", g_rom_name, (unsigned)g_romcrc);
    return 1;
}


/* ------------------------------------------------------------------ */
/* Bucle de partida (SOLO y 2 vs 2)                                    */
/* Cada consola manda en un solo mensaje sus 2 mandos (v3: 16 bits bajos = mando 1 de esa consola, 16 altos = mando 2).  */
/* Host: jugadores 1 y 2. El que se une: jugadores 3 y 4.                                                              */
/* ------------------------------------------------------------------ */
static uint32_t local_bits_pair(int role, uint32_t frame)
{
#ifdef NESNET_HOST
    int base = role == 1 ? 2 : 0;           /* pruebas: host = jugadores 0 y 1, cliente = jugadores 2 y 3 */
    return (uint32_t)swallow_filter(0, script_input(base, frame)) | ((uint32_t)swallow_filter(1, script_input(base + 1, frame)) << 16);
#else
    (void)role; (void)frame;
    return (uint32_t)swallow_filter(0, pad_nes_bits(0)) | ((uint32_t)swallow_filter(1, pad_nes_bits(1)) << 16);
#endif
}

/* role: 0 = host (P1+P2), 1 = el que se une (P3+P4), -1 = SOLO (2 mandos locales, sin red),
 *       -2 = referencia de pruebas: 4 jugadores locales con retraso D */
static int session_loop(int role, int D, uint32_t maxframes)
{
    uint32_t loc[RING], rem[RING];
    uint8_t  have[RING];
    uint32_t mine_f[RING], mine_c[RING], rem_f[RING], rem_c[RING];
    uint32_t frame = 0, last_rx = now_ms();
    uint32_t rst[RST_MAX];
    int i, ended_ok = 1, peer_gone = 0, peer_quit = 0, user_exit = 0;
    int pad_on = 0, pad_next = 0;             /* v0.3.9: "2 EN MANDO 1" aplicado / pedido por el host (solo 1 vs 1) */
    uint32_t pad_F = NO_FRAME; int pad_val = 0;
    char ov[64];
    /* v0.2.7: estado guardado pendiente de cargar en el cuadro st_in_F (el host lo lee de su ranura; el invitado lo recibe por red) */
    uint8_t *st_in = NULL;
    size_t st_in_n = 0;
    uint32_t st_in_F = NO_FRAME;
    const char *stage0;

    memset(loc, 0, sizeof loc); memset(rem, 0, sizeof rem); memset(have, 0, sizeof have);
    for (i = 0; i < RING; i++) { mine_f[i] = NO_FRAME; rem_f[i] = NO_FRAME; mine_c[i] = rem_c[i] = 0; }
    for (i = 0; i < RST_MAX; i++) rst[i] = NO_FRAME;
    memset(&g_gsw, 0, sizeof g_gsw); g_gsw.go = NO_FRAME; g_sw_pending = 0;      /* v0.3.9: cambio de juego */
    g_pads_menu = (role == 0 && g_one) ? 0 : -1;                                  /* v0.3.9: 2 EN MANDO 1 siempre empieza apagado */
    if (role >= 0) for (i = 0; i < D; i++) have[i] = 1;

    g_run_hash = 2166136261u; g_frames_done = 0; g_desyncs = 0; g_first_desync = NO_FRAME;
    g_stage = role == 0 ? "juego-host" : role == 1 ? "juego-cliente" : role == -1 ? "juego-solo" : "juego-ref";
    stage0 = g_stage;
    g_hash_on = (role != -1);               /* v0.2.2: el hash por imagen solo se calcula online (o en la sesion de referencia) */
    g_ingame = 1;                           /* v0.2.6: desde aqui la imagen usa la pantalla elegida en OPCIONES */
    logf_("sesion: rol=%d hash_por_imagen=%s", role, g_hash_on ? "si" : "no (solo)");
    pf_window_reset();
    sk_reset();

#define COMPARE(f) do { uint32_t _f = (f); \
        if (mine_f[_f % RING] == _f && rem_f[_f % RING] == _f && \
            mine_c[_f % RING] != rem_c[_f % RING]) { \
            if (!g_desyncs) { g_first_desync = _f; logf_("DESYNC en frame %u", (unsigned)_f); } \
            g_desyncs++; \
            mine_f[_f % RING] = NO_FRAME; } } while (0)

    (void)exit_pressed(1, 0);               /* ignora un R2 que siga apretado desde antes */
    (void)shot_pressed(1, 0); g_shot_req = 0;          /* v0.3.5: lo mismo con L2 (captura) */
    if (role == -1) cheats_session_start();           /* v0.3.5: trucos solo en SOLO */
    else if (g_cht_applied) { retro_cheat_reset(); g_cht_applied = 0; }   /* (no deberia pasar: al salir de SOLO ya se quitan) */

    while (g_running && (maxframes == 0 || frame < maxframes)) {
        uint16_t p1, p2, p3, p4;
        unsigned long long tf0 = now_us(), tfp;
        pump();
        tfp = now_us();
        pf_pump_cur = tfp - tf0;
        /* v0.3.9: cambio de juego: llego el cuadro de corte (se mira ANTES de mandar la entrada de este cuadro) */
        if (g_gsw.go != NO_FRAME && frame >= g_gsw.go) { g_sw_pending = 1; goto out; }
        if (g_gsw.asked && now_ms() - g_gsw.asked_ms > 20000) { g_gsw.asked = 0; toast("TU AMIGO NO RESPONDIO"); logf_("cambio de juego: sin respuesta del amigo (20 s)"); }

        /* R3 del mando 1 de esta consola abre el menu: SOLO = continuar / guardar y cargar estado / reiniciar / salir;
         * online = continuar / reiniciar / salir (reiniciar y salir valen para los dos). Se mira antes de mandar la
         * entrada de este cuadro; si el menu sigue abierto, el otro lado simplemente espera como siempre. */
        if (role != -2 && shot_pressed(0, frame)) g_shot_req = 1;        /* v0.3.5: L2 = captura (se toma despues de emular este cuadro) */
        if (role != -2 && exit_pressed(0, frame) && !(st_in && st_in_F > frame)) {   /* v0.2.7: con un estado por cargarse en unos cuadros no se abre el menu */
            int xr = solo_menu(role >= 0, role == 0);
            if (xr == 1) { user_exit = 1; logf_("salida pedida por el jugador (R2) en frame %u", (unsigned)frame); goto out; }
            if (xr >= 30 && xr <= 32 && role == -1) {          /* v0.3.5: ADAPTADOR (solo juego local): se guarda por juego y se reinicia el juego */
                g_ladp = xr - 30; ladp_set(g_ladp); g_ladp_restart = 1;
                logf_("adaptador %s para este juego (crc %08X): reinicio el juego", ladp_names[g_ladp], (unsigned)g_romcrc);
                goto out;
            }
            if (xr == 4 && role == 0 && g_one) {                 /* v0.3.9: "2 EN MANDO 1" (solo el host): los dos lo aplican en el cuadro F */
                Msg rq;
                uint32_t F = frame + (uint32_t)D;
                pad_next = !pad_next;
                memset(&rq, 0, sizeof rq); rq.type = M_PADS; rq.frame = F; rq.v1 = (uint32_t)pad_next;
                if (!peer_gone && !net_send(&rq)) peer_gone = 1;
                pad_F = F; pad_val = pad_next; g_pads_menu = pad_next;
                logf_("2 en mando 1: %s pedido en el frame %u; los dos lo aplican en el frame %u", pad_next ? "ACTIVADO" : "DESACTIVADO", (unsigned)frame, (unsigned)F);
            }
            if (xr == 3 && role == 0) { if (!gsw_ask_host()) peer_gone = 1; }       /* v0.3.9: cambiar de juego (solo el host) */
            if (xr == 2) {
                if (role >= 0) {
                    Msg rq;
                    uint32_t F = frame + (uint32_t)D;
                    memset(&rq, 0, sizeof rq); rq.type = M_RESET; rq.frame = F;
                    if (!peer_gone && !net_send(&rq)) peer_gone = 1;
                    rst_add(rst, F);
                    logf_("reinicio pedido por el jugador (R2) en frame %u: los dos reinician en el frame %u", (unsigned)frame, (unsigned)F);
                } else {
                    retro_reset();
                    logf_("juego reiniciado por el jugador (R2) en frame %u", (unsigned)frame);
                }
            } else if (xr >= 10 && xr < 10 + STATE_SLOTS && (role == -1 || role == 0)) {   /* v0.2.7: el host tambien guarda en ONLINE (solo escribe su ranura: no toca la partida) */
                char tb[40];
                snprintf(tb, sizeof tb, state_save(xr - 10) ? "ESTADO GUARDADO EN RANURA %d" : "NO SE PUDO GUARDAR (RANURA %d)", xr - 9);
                toast(tb);
            } else if (xr >= 20 && xr < 20 + STATE_SLOTS && role == -1) {
                char tb[40];
                int lr = state_load(xr - 20);
                snprintf(tb, sizeof tb, lr > 0 ? "ESTADO CARGADO: RANURA %d" : "NO SE PUDO CARGAR (RANURA %d)", xr - 19);
                toast(tb);
            } else if (xr >= 20 && xr < 20 + STATE_SLOTS && role == 0) {
                /* v0.2.7: el host carga un estado EN ONLINE. Se lo manda al invitado (M_STATE + datos) ANTES de su entrada de este cuadro y los
                 * dos lo cargan justo antes de emular el cuadro F = frame + D (mismo truco que el reinicio sincronizado). Mientras llegan
                 * los datos los dos esperan (el juego se detiene unos segundos); no se pierde ni se adelanta ningun cuadro. */
                uint8_t *sb = NULL;
                size_t sn = 0;
                char tb[40];
                if (!state_read(xr - 20, &sb, &sn)) {
                    snprintf(tb, sizeof tb, "NO SE PUDO CARGAR (RANURA %d)", xr - 19);
                    toast(tb);
                } else {
                    uint32_t F = frame + (uint32_t)D, t0 = now_ms();
                    Msg rq;
                    memset(&rq, 0, sizeof rq);
                    rq.type = M_STATE; rq.frame = F; rq.v1 = (uint32_t)sn; rq.v2 = crc32_buf(sb, sn);
                    g_stage = "enviando-estado";
                    if (!peer_gone && (!net_send(&rq) || !net_send_raw(sb, sn))) peer_gone = 1;
                    g_stage = stage0;
                    logf_("estado: ranura %d (%u bytes, crc %08X) enviado en %u ms; los dos lo cargan en el frame %u (pedido en el %u)",
                          xr - 19, (unsigned)sn, (unsigned)rq.v2, (unsigned)(now_ms() - t0), (unsigned)F, (unsigned)frame);
                    free(st_in);
                    st_in = sb; st_in_n = sn; st_in_F = F;
                }
            }
            last_rx = now_ms();
            pf_cur_reset(); tf0 = now_us();       /* el tiempo con el menu abierto no cuenta */
            sk_reset();
        }

        if (role == -1) {
            uint32_t b = local_bits_pair(0, frame);
            p1 = (uint16_t)(b & 0xFFFF); p2 = (uint16_t)(b >> 16); p3 = p4 = 0;
            local_bits_34(&p3, &p4, frame);                    /* v0.3.5: mandos 3 y 4 (4-Way, Team Player, J-Cart); un juego normal los ignora */
        } else if (role == -2) {
#ifdef NESNET_HOST
            uint32_t f0 = frame >= (uint32_t)D ? frame - (uint32_t)D : 0;
            int ok0 = frame >= (uint32_t)D;
            p1 = ok0 ? script_input(0, f0) : 0;
            p2 = ok0 ? script_input(1, f0) : 0;
            p3 = ok0 ? script_input(2, f0) : 0;
            p4 = ok0 ? script_input(3, f0) : 0;
#else
            p1 = p2 = p3 = p4 = 0;           /* la referencia solo existe en la version de pruebas (PC) */
#endif
        } else {
            Msg m;
            uint32_t tgt = frame + (uint32_t)D;
            uint32_t bits = local_bits_pair(role, frame);
            unsigned long long tn0 = now_us();
            loc[tgt % RING] = bits;

            memset(&m, 0, sizeof m);
            m.type = M_INPUT; m.v3 = bits; m.frame = tgt;
            if (frame > 0) { m.v1 = frame - 1; m.v2 = mine_c[(frame - 1) % RING]; } else { m.v1 = NO_FRAME; }
            if (!peer_gone && !net_send(&m)) peer_gone = 1;   /* lo decide el bucle de espera */

            for (;;) {
                int r;
                if (peer_gone) {
                    /* el otro lado cerro: seguimos solo mientras queden entradas ya recibidas */
                    if (have[frame % RING]) break;
                    g_err = peer_quit ? "EL AMIGO SALIO DE LA PARTIDA" : "SE PERDIO LA CONEXION";
                    ended_ok = 0; goto out;
                }
                r = net_recv(&m, have[frame % RING] ? 0 : 100);
                if (r < 0) { if (!g_running) goto out; peer_gone = 1; continue; }
                if (r == 0) {
                    if (have[frame % RING]) break;
                    if (!g_running) goto out;
                    if (now_ms() - last_rx > 15000) { g_err = "EL AMIGO NO RESPONDE (15 S)"; ended_ok = 0; goto out; }
                    continue;
                }
                last_rx = now_ms();
                if (m.type == M_INPUT) {
                    rem[m.frame % RING] = m.v3;
                    have[m.frame % RING] = 1;
                    if (m.v1 != NO_FRAME) { rem_f[m.v1 % RING] = m.v1; rem_c[m.v1 % RING] = m.v2; COMPARE(m.v1); }
                } else if (m.type == M_STATE) {
                    /* v0.2.7: el host manda un estado guardado: lo recibo entero y lo cargo en el cuadro m.frame (nunca se pasa de largo:
                     * no puedo emular m.frame sin la entrada del host, que viene DESPUES de este mensaje). Si algo no cuadra, se termina
                     * la partida con aviso: cargar el estado en un solo lado la desincronizaria. */
                    uint8_t *sb;
                    if (m.v1 == 0 || m.v1 > STATE_MAX || (size_t)m.v1 != retro_serialize_size() || m.frame < frame) {
                        g_err = "ESTADO DEL HOST NO VALIDO"; ended_ok = 0; goto out;
                    }
                    sb = (uint8_t *)malloc(m.v1);
                    if (!sb) { g_err = "SIN MEMORIA PARA EL ESTADO"; ended_ok = 0; goto out; }
                    g_stage = "recibiendo-estado";
                    if (!net_recv_raw(sb, m.v1)) { free(sb); if (!g_running) goto out; peer_gone = 1; continue; }
                    g_stage = stage0;
                    if (crc32_buf(sb, m.v1) != m.v2) { free(sb); g_err = "ESTADO RECIBIDO CON ERRORES"; ended_ok = 0; goto out; }
                    free(st_in);
                    st_in = sb; st_in_n = m.v1; st_in_F = m.frame;
                    last_rx = now_ms();
                    logf_("estado recibido del host: %u bytes, crc %08X; lo cargo en el frame %u (voy en el %u)", (unsigned)m.v1, (unsigned)m.v2, (unsigned)m.frame, (unsigned)frame);
                } else if (m.type == M_RESET) {
                    rst_add(rst, m.frame);
                } else if (m.type == M_PADS) {                      /* v0.3.9: el host cambia "2 EN MANDO 1" */
                    pad_F = m.frame; pad_val = m.v1 ? 1 : 0;
                } else if (m.type == M_GAME) {                      /* v0.3.9: cambio de juego */
                    if (!gsw_on_msg(&m, role, frame, D)) peer_gone = 1;
                } else if (m.type == M_QUIT) {
                    peer_quit = 1; peer_gone = 1;
                }
                if (g_gsw.go != NO_FRAME && frame >= g_gsw.go) { g_sw_pending = 1; goto out; }   /* el corte llego mientras esperaba */
            }
            pf_net_cur = now_us() - tn0;
            have[frame % RING] = 0;
            {
                uint32_t mine = loc[frame % RING], theirs = rem[frame % RING];
                uint32_t hb = (role == 0) ? mine : theirs;      /* mandos del host */
                uint32_t cb = (role == 0) ? theirs : mine;      /* mandos del que se une */
                if (g_one && pad_F == frame) {                  /* v0.3.9: mismo cuadro en los dos lados */
                    pad_on = pad_val; pad_F = NO_FRAME;
                    toast(pad_on ? "2 EN MANDO 1: ACTIVADO" : "2 EN MANDO 1: DESACTIVADO");
                    logf_("2 en mando 1 %s en el frame %u", pad_on ? "activado" : "desactivado", (unsigned)frame);
                }
                if (g_one && pad_on) {                          /* v0.3.9: los dos mandos mueven el puerto izquierdo (se juntan los botones) */
                    p1 = (uint16_t)((hb | cb) & 0xFFFF); p2 = 0;
                    p3 = p4 = 0;
                } else if (g_one) {                                    /* v0.2: 1 vs 1: host = mando 1 (puerto 1), el que se une = mando 2 (puerto 2) */
                    p1 = (uint16_t)(hb & 0xFFFF); p2 = (uint16_t)(cb & 0xFFFF);
                    p3 = p4 = 0;
                } else {
                    p1 = (uint16_t)(hb & 0xFFFF); p2 = (uint16_t)(hb >> 16);
                    p3 = (uint16_t)(cb & 0xFFFF); p4 = (uint16_t)(cb >> 16);
                }
            }
        }

        /* reinicio sincronizado (o, en las pruebas de PC, el de la referencia) justo antes de emular este cuadro */
        {
            int due = rst_due(rst, frame);
#ifdef NESNET_HOST
            if (role == -2 && (frame == g_ref_reset[0] || frame == g_ref_reset[1])) due = 1;
#endif
            if (due) { retro_reset(); logf_("reinicio aplicado en el frame %u", (unsigned)frame); }
        }
        if (st_in && st_in_F == frame) {                  /* v0.2.7: estado del host (el mismo bloque en los dos lados) justo antes de este cuadro */
            int okl = retro_unserialize(st_in, st_in_n) ? 1 : 0;
            logf_("estado cargado en el frame %u: %u bytes, crc %08X %s", (unsigned)frame, (unsigned)st_in_n, (unsigned)crc32_buf(st_in, st_in_n), okl ? "OK" : "FALLO");
            toast(role == 0 ? (okl ? "ESTADO CARGADO" : "NO SE PUDO CARGAR") : "EL HOST CARGO UN ESTADO");
            free(st_in);
            st_in = NULL; st_in_n = 0; st_in_F = NO_FRAME;
        }

#ifdef NESNET_HOST
        { const char *b = getenv("NESNET_BREAK");        /* prueba: corrompe a proposito un cuadro */
          if (b && role == 1 && frame >= (uint32_t)atoi(b) && frame < (uint32_t)atoi(b) + 30) p3 ^= 0xFFF; }
        { const char *b = getenv("NESNET_BREAK1");       /* v0.3.3 prueba: igual pero en el mando 1 (la ROM de prueba solo lee ese) */
          if (b && role == 1 && frame >= (uint32_t)atoi(b) && frame < (uint32_t)atoi(b) + (getenv("NESNET_BREAKN") ? (uint32_t)atoi(getenv("NESNET_BREAKN")) : 1u)) p1 ^= 0x0F0; }
#endif
        g_hash_now = (frame & 3) == 0;      /* v0.3.3: huella 1 de cada 4 cuadros (las dos PS3 igual) */
        if (!g_hash_now) g_frame_crc = 0;
        g_vid_fresh = 0;
        step_frame4(p1, p2, p3, p4);
        g_hash_now = 1;
        shot_poll();                                                     /* v0.3.6: recoge la captura que se guardaba en el hilo */
        if (g_shot_req && g_vid_fresh) { g_shot_req = 0; shot_do(); }   /* v0.3.5: captura limpia: g_fb todavia no tiene textos */

        mine_f[frame % RING] = frame;
        mine_c[frame % RING] = g_frame_crc;
        if (role >= 0) COMPARE(frame);
        g_run_hash = fnv_u32(g_run_hash, g_frame_crc);

        if (role >= 0 && netinfo_show(frame)) {
            if (g_desyncs) snprintf(ov, sizeof ov, "DESYNC EN FRAME %u", (unsigned)g_first_desync);
            else if (g_netinfo == 1) snprintf(ov, sizeof ov, "%s %s DELAY %d (%dMS) FPS %u TRABAS %u", g_one ? "1V1" : "2V2", g_one ? (role == 0 ? "P1" : "P2") : (role == 0 ? "P1+P2" : "P3+P4"), D, D * 17, (unsigned)g_ni_fps, (unsigned)g_ni_st);
            else snprintf(ov, sizeof ov, "MEGAGENESIS %s  %s  DELAY %d", g_one ? "1V1" : "2V2", g_one ? (role == 0 ? "P1" : "P2") : (role == 0 ? "P1+P2" : "P3+P4"), D);
            ui_text(g_vx + 2, g_vy + 2, ov, 1, g_desyncs ? 0xFFFF4040 : 0xFFFFFFFF);
        }
        if (g_toast_n > 0) { ui_text(g_vx + 4, g_vy + g_vh - 12, g_toast, 1, 0xFFFFFF40); g_toast_n--; }
        {
            /* v0.2.5: si va atrasado, este cuadro no se dibuja (ver sk_should_skip); todo lo demas del cuadro ya se hizo */
            unsigned long long tn = now_us(), part = tn - tf0, tt, idle, wk, drew;
            int skipped;
            part = part > pf_net_cur ? part - pf_net_cur : 0;
            skipped = sk_should_skip(part);
            if (skipped) { g_stage = "ok"; heartbeat(); } else { g_vis_use = 1; present(); g_vis_use = 0; }
            tn = now_us();
            tt = tn - tf0; idle = pf_wait_cur + pf_net_cur;
            wk = tt > idle ? tt - idle : 0;
            drew = pf_draw_cur > pf_wait_cur ? pf_draw_cur - pf_wait_cur : 0;
            sk_account(wk, drew, skipped);
        }
        pf_frame_end(tf0);
        if (role >= 0 && g_netinfo == 1) netinfo_tick();
        frame++;
        g_frames_done = frame;
        if (role == -1 && (frame % 300) == 0) sram_save(0);      /* guardado de bateria cada ~5 s si cambio (solo SOLO) */
    }
out:
    if (g_cht_applied) { retro_cheat_reset(); g_cht_applied = 0; }   /* v0.3.5: se quitan los trucos con el mismo juego cargado */
    shot_wait();                            /* v0.3.6: termina de guardar la captura en curso antes de volver a los menus */
    g_ingame = 0;                           /* v0.2.6: al salir de la partida, los menus vuelven a MENU_SCREEN */
    free(st_in);                            /* v0.2.7: estado pendiente que nunca llego a cargarse */
    st_in = NULL;
    g_pads_menu = -1;                       /* v0.3.9 */
    if (role >= 0 && g_net >= 0 && !g_sw_pending) {       /* v0.3.9: en un cambio de juego no se avisa de salida */
        Msg q; memset(&q, 0, sizeof q); q.type = M_QUIT; net_send(&q);
        if (user_exit) {
            /* vacia lo que el otro lado alcance a mandar (hasta 300 ms o hasta que cierre), para que
             * al cerrar el socket no se pierda el aviso de salida (cerrar con datos sin leer lo descarta) */
            uint32_t t0 = now_ms();
            while (now_ms() - t0 < 300) { if (net_recv(&q, 20) < 0) break; }
        }
    }
#undef COMPARE
#ifdef NESNET_HOST
    if (getenv("NESNET_RAMDUMP")) {            /* prueba: lo que el juego leyo de los mandos (RAM $20-$2F, ver mkrom.py) */
        const uint8_t *ram = (const uint8_t *)retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
        if (ram) {
            int k;
            printf("RAM role=%d auto:", role);
            for (k = 0x20; k < 0x30; k++) printf(" %02X", ram[k]);
            printf(" | manual par:");
            for (k = 0x40; k < 0x46; k++) printf(" %02X", ram[k]);
            printf(" impar:");
            for (k = 0x48; k < 0x4E; k++) printf(" %02X", ram[k]);
            printf("\n");
        }
    }
#endif
    return ended_ok;
}

/* ------------------------------------------------------------------ */
/* Interfaz                                                            */
/* ------------------------------------------------------------------ */
static void ui_show(const char *l1, const char *l2, const char *l3);
static void ui_message(const char *l1, const char *l2, int frames);
/* ------------------------------------------------------------------ */
/* v0.3.0: caratulas (PNG propio: inflate + filtros) y pantallas a 1280x720                                          */
/* ------------------------------------------------------------------ */
typedef struct { const uint8_t *s; size_t n, p; uint32_t bb; int bc; uint8_t *o; size_t on, oc; int err; } HrInf;
typedef struct { uint16_t cnt[16]; uint16_t sym[288]; } HrHuf;

static int hr_inf_bits(HrInf *z, int n)
{
    int v;
    while (z->bc < n) {
        if (z->p >= z->n) { z->err = 1; return 0; }
        z->bb |= (uint32_t)z->s[z->p++] << z->bc;
        z->bc += 8;
    }
    v = (int)(z->bb & ((1u << n) - 1u));
    z->bb >>= n; z->bc -= n;
    return v;
}

static void hr_huf_build(HrHuf *h, const uint8_t *len, int n)
{
    int i, off[16];
    memset(h->cnt, 0, sizeof h->cnt);
    for (i = 0; i < n; i++) h->cnt[len[i]]++;
    h->cnt[0] = 0;
    off[1] = 0;
    for (i = 1; i < 15; i++) off[i + 1] = off[i] + h->cnt[i];
    for (i = 0; i < n; i++) if (len[i]) h->sym[off[len[i]]++] = (uint16_t)i;
}

static int hr_huf_dec(HrInf *z, const HrHuf *h)
{
    int code = 0, first = 0, index = 0, len;
    for (len = 1; len <= 15; len++) {
        int count;
        code |= hr_inf_bits(z, 1);
        if (z->err) return -1;
        count = h->cnt[len];
        if (code - count < first) return h->sym[index + (code - first)];
        index += count; first += count; first <<= 1; code <<= 1;
    }
    return -1;
}

static int hr_inf_codes(HrInf *z, const HrHuf *lc, const HrHuf *dc)
{
    static const uint16_t lb[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
    static const uint8_t  le[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
    static const uint16_t db[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
    static const uint8_t  de[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };
    for (;;) {
        int sym = hr_huf_dec(z, lc);
        if (sym < 0 || z->err) return 0;
        if (sym < 256) {
            if (z->on >= z->oc) return 0;
            z->o[z->on++] = (uint8_t)sym;
        } else if (sym == 256) {
            return 1;
        } else {
            int len, dist, ds;
            size_t k;
            sym -= 257;
            if (sym >= 29) return 0;
            len = lb[sym] + hr_inf_bits(z, le[sym]);
            ds = hr_huf_dec(z, dc);
            if (ds < 0 || ds >= 30 || z->err) return 0;
            dist = db[ds] + hr_inf_bits(z, de[ds]);
            if (z->err || (size_t)dist > z->on || z->on + (size_t)len > z->oc) return 0;
            for (k = 0; k < (size_t)len; k++) { z->o[z->on] = z->o[z->on - (size_t)dist]; z->on++; }
        }
    }
}

/* zlib: 1 = bien (z->on bytes escritos) */
static int hr_inflate(const uint8_t *src, size_t n, uint8_t *out, size_t cap, size_t *outn)
{
    if (n < 2 || (src[0] & 15) != 8 || ((src[0] << 8) | src[1]) % 31 != 0 || (src[1] & 32)) return 0;
    return hr_inflate_raw(src + 2, n - 2, out, cap, outn);
}
/* v0.3.2: deflate "crudo" (sin la cabecera zlib): lo usan el PNG (via hr_inflate) y las ROMs en .zip. 1 = bien */
static int hr_inflate_raw(const uint8_t *src, size_t n, uint8_t *out, size_t cap, size_t *outn)
{
    HrInf z;
    static HrHuf lc, dc;
    int last;
    memset(&z, 0, sizeof z);
    z.s = src; z.n = n; z.o = out; z.oc = cap;
    do {
        int type;
        last = hr_inf_bits(&z, 1);
        type = hr_inf_bits(&z, 2);
        if (z.err) return 0;
        if (type == 0) {
            int len, nlen;
            z.bb = 0; z.bc = 0;
            if (z.p + 4 > z.n) return 0;
            len = z.s[z.p] | (z.s[z.p + 1] << 8);
            nlen = z.s[z.p + 2] | (z.s[z.p + 3] << 8);
            z.p += 4;
            if ((len ^ 0xFFFF) != nlen || z.p + (size_t)len > z.n || z.on + (size_t)len > z.oc) return 0;
            memcpy(z.o + z.on, z.s + z.p, (size_t)len);
            z.on += (size_t)len; z.p += (size_t)len;
        } else if (type == 1) {
            uint8_t l[320];
            int i;
            for (i = 0; i < 144; i++) l[i] = 8;
            for (; i < 256; i++) l[i] = 9;
            for (; i < 280; i++) l[i] = 7;
            for (; i < 288; i++) l[i] = 8;
            hr_huf_build(&lc, l, 288);
            for (i = 0; i < 30; i++) l[i] = 5;
            hr_huf_build(&dc, l, 30);
            if (!hr_inf_codes(&z, &lc, &dc)) return 0;
        } else if (type == 2) {
            static const uint8_t order[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };
            uint8_t l[320];
            int nlen = hr_inf_bits(&z, 5) + 257, ndist = hr_inf_bits(&z, 5) + 1, ncode = hr_inf_bits(&z, 4) + 4, i, idx;
            HrHuf cl;
            if (z.err || nlen > 286 || ndist > 30) return 0;
            memset(l, 0, sizeof l);
            for (i = 0; i < ncode; i++) l[order[i]] = (uint8_t)hr_inf_bits(&z, 3);
            if (z.err) return 0;
            hr_huf_build(&cl, l, 19);
            idx = 0;
            memset(l, 0, sizeof l);
            while (idx < nlen + ndist) {
                int sym = hr_huf_dec(&z, &cl);
                if (sym < 0 || z.err) return 0;
                if (sym < 16) l[idx++] = (uint8_t)sym;
                else {
                    int rep, prev = 0;
                    if (sym == 16) { if (idx == 0) return 0; prev = l[idx - 1]; rep = 3 + hr_inf_bits(&z, 2); }
                    else if (sym == 17) rep = 3 + hr_inf_bits(&z, 3);
                    else rep = 11 + hr_inf_bits(&z, 7);
                    if (idx + rep > nlen + ndist) return 0;
                    while (rep--) l[idx++] = (uint8_t)prev;
                }
            }
            hr_huf_build(&lc, l, nlen);
            hr_huf_build(&dc, l + nlen, ndist);
            if (!hr_inf_codes(&z, &lc, &dc)) return 0;
        } else return 0;
    } while (!last);
    *outn = z.on;
    return 1;
}

static int hr_paeth(int a, int b, int c)
{
    int p = a + b - c, pa = p > a ? p - a : a - p, pb = p > b ? p - b : b - p, pc = p > c ? p - c : c - p;
    return (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
}

static uint32_t hr_be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

#define HR_PNG_MAXPIX (4u * 1024u * 1024u)
/* Decodifica un PNG (sin entrelazado). Devuelve NULL si salio bien (*pix = w*h ARGB, con malloc) o el motivo del fallo. */
static const char *hr_png_decode(const uint8_t *f, size_t fn, uint32_t **pix, int *pw, int *ph)
{
    size_t pos = 8, zn = 0, rawn = 0, rb, rawcap;
    uint8_t *z = NULL, *raw = NULL, pal[256][4];
    uint32_t w = 0, h = 0, y, x;
    int depth = 0, ct = -1, il = 0, have_hdr = 0, ch, bpp, npal = 0, i;
    uint32_t *out = NULL;
    const char *err = "PNG DANADO";
    memset(pal, 255, sizeof pal);
    *pix = NULL;
    if (fn < 33 || memcmp(f, "\x89PNG\r\n\x1a\n", 8)) return "NO ES UN PNG";
    z = (uint8_t *)malloc(fn);
    if (!z) return "SIN MEMORIA";
    while (pos + 12 <= fn) {
        uint32_t cl = hr_be32(f + pos);
        const uint8_t *tp = f + pos + 4, *cd = f + pos + 8;
        if ((size_t)cl > fn - pos - 12) { err = "PNG CORTADO"; goto fail; }
        if (!memcmp(tp, "IHDR", 4) && cl >= 13) {
            w = hr_be32(cd); h = hr_be32(cd + 4); depth = cd[8]; ct = cd[9]; il = cd[12];
            if (cd[10] != 0 || cd[11] != 0) { err = "PNG NO SOPORTADO"; goto fail; }
            have_hdr = 1;
        } else if (!memcmp(tp, "PLTE", 4)) {
            npal = (int)(cl / 3); if (npal > 256) npal = 256;
            for (i = 0; i < npal; i++) { pal[i][0] = cd[i * 3]; pal[i][1] = cd[i * 3 + 1]; pal[i][2] = cd[i * 3 + 2]; }
        } else if (!memcmp(tp, "tRNS", 4) && ct == 3) {
            for (i = 0; i < (int)cl && i < 256; i++) pal[i][3] = cd[i];
        } else if (!memcmp(tp, "IDAT", 4)) {
            memcpy(z + zn, cd, cl); zn += cl;
        } else if (!memcmp(tp, "IEND", 4)) break;
        pos += 12 + (size_t)cl;
    }
    if (!have_hdr || !zn) { err = "PNG INCOMPLETO"; goto fail; }
    if (il) { err = "PNG ENTRELAZADO NO SOPORTADO"; goto fail; }
    if (w < 1 || h < 1 || w > 8192 || h > 8192 || (uint64_t)w * h > HR_PNG_MAXPIX) { err = "IMAGEN MUY GRANDE"; goto fail; }
    switch (ct) {
    case 0: ch = 1; if (depth != 1 && depth != 2 && depth != 4 && depth != 8 && depth != 16) { err = "PNG NO SOPORTADO"; goto fail; } break;
    case 2: ch = 3; if (depth != 8 && depth != 16) { err = "PNG NO SOPORTADO"; goto fail; } break;
    case 3: ch = 1; if (depth != 1 && depth != 2 && depth != 4 && depth != 8) { err = "PNG NO SOPORTADO"; goto fail; } break;
    case 4: ch = 2; if (depth != 8 && depth != 16) { err = "PNG NO SOPORTADO"; goto fail; } break;
    case 6: ch = 4; if (depth != 8 && depth != 16) { err = "PNG NO SOPORTADO"; goto fail; } break;
    default: err = "PNG NO SOPORTADO"; goto fail;
    }
    rb = ((size_t)w * (size_t)ch * (size_t)depth + 7) / 8;
    bpp = (ch * depth + 7) / 8;
    rawcap = (rb + 1) * (size_t)h;
    raw = (uint8_t *)malloc(rawcap);
    out = (uint32_t *)malloc((size_t)w * h * 4);
    if (!raw || !out) { err = "SIN MEMORIA"; goto fail; }
    if (!hr_inflate(z, zn, raw, rawcap, &rawn) || rawn < rawcap) { err = "PNG DANADO"; goto fail; }
    free(z); z = NULL;
    for (y = 0; y < h; y++) {
        uint8_t *row = raw + (size_t)y * (rb + 1), *prev = y ? raw + (size_t)(y - 1) * (rb + 1) + 1 : NULL;
        int ft = row[0];
        size_t k;
        uint8_t *d = row + 1;
        if (ft > 4) { err = "PNG DANADO"; goto fail; }
        for (k = 0; k < rb; k++) {
            int a = k >= (size_t)bpp ? d[k - (size_t)bpp] : 0, b = prev ? prev[k] : 0, c = (prev && k >= (size_t)bpp) ? prev[k - (size_t)bpp] : 0, v = d[k];
            switch (ft) {
            case 1: v += a; break;
            case 2: v += b; break;
            case 3: v += (a + b) >> 1; break;
            case 4: v += hr_paeth(a, b, c); break;
            default: break;
            }
            d[k] = (uint8_t)v;
        }
        for (x = 0; x < w; x++) {
            int r, g, bl, al = 255;
            if (ct == 0 || ct == 3) {
                int idx;
                if (depth == 8) idx = d[x];
                else if (depth == 16) idx = d[x * 2];
                else idx = (d[(x * (uint32_t)depth) >> 3] >> (8 - depth - (int)((x * (uint32_t)depth) & 7))) & ((1 << depth) - 1);
                if (ct == 3) { r = pal[idx][0]; g = pal[idx][1]; bl = pal[idx][2]; al = pal[idx][3]; }
                else { if (depth < 8) idx = idx * 255 / ((1 << depth) - 1); r = g = bl = idx; }
            } else if (ct == 2) {
                int st = depth == 16 ? 2 : 1;
                r = d[x * 3 * st]; g = d[x * 3 * st + st]; bl = d[x * 3 * st + 2 * st];
            } else if (ct == 4) {
                int st = depth == 16 ? 2 : 1;
                r = g = bl = d[x * 2 * st]; al = d[x * 2 * st + st];
            } else {
                int st = depth == 16 ? 2 : 1;
                r = d[x * 4 * st]; g = d[x * 4 * st + st]; bl = d[x * 4 * st + 2 * st]; al = d[x * 4 * st + 3 * st];
            }
            if (al != 255) { r = (r * al + 8 * (255 - al)) / 255; g = (g * al + 12 * (255 - al)) / 255; bl = (bl * al + 40 * (255 - al)) / 255; }
            out[(size_t)y * w + x] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)bl;
        }
    }
    free(raw);
    *pix = out; *pw = (int)w; *ph = (int)h;
    return NULL;
fail:
    free(z); free(raw); free(out);
    return err;
}

/* ---- caratulas: USRDIR/covers/<nombre de la ROM sin extension>.png ---- */
#define HR_COVMAX 600
#define HR_COV_W 312
#define HR_COV_H 400                 /* v0.3.2: carátula vertical grande (antes 312 x 280) */
static char g_cov_names[HR_COVMAX][100];
static int  g_cov_n;
static uint32_t g_cov_pix[HR_COV_W * HR_COV_H];
static int  g_cov_w, g_cov_h, g_cov_state;           /* state: 0 = esperando, 1 = lista, 2 = no hay archivo, 3 = error */
static const char *g_cov_err = "";

static int hr_ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
    }
    return *a == *b;
}

static void hr_cov_scan(void)
{
    char path[320];
    DIR *d;
    struct dirent *e;
    g_cov_n = 0;
    snprintf(path, sizeof path, "%s/covers", g_dir);
    d = opendir(path);
    if (!d) {
        mkdir(path, 0777);                   /* la crea para que se sepa donde van las caratulas (como en NesNet) */
        d = opendir(path);
        if (!d) { logf_("covers: no existe %s y no pude crearla", path); return; }
        logf_("covers: carpeta creada: %s", path);
    }
    while ((e = readdir(d)) != NULL && g_cov_n < HR_COVMAX) {
        size_t n = strlen(e->d_name);
        if (n > 4 && n < sizeof g_cov_names[0] && hr_ieq(e->d_name + n - 4, ".png")) { memcpy(g_cov_names[g_cov_n], e->d_name, n + 1); g_cov_n++; }
    }
    closedir(d);
    logf_("covers: %d archivos .png en %s", g_cov_n, path);
}

/* nombre de la ROM sin la extension (lo que se busca en covers/) */
static void hr_rom_base(const char *name, char *out, size_t cap)
{
    const char *dot = strrchr(name, '.');
    size_t n = dot && dot > name ? (size_t)(dot - name) : strlen(name);
    if (n >= cap) n = cap - 1;
    memcpy(out, name, n);
    out[n] = 0;
}

static void hr_cov_fit(const uint32_t *src, int sw, int sh)
{
    int dw, dh, dx, dy;
    if ((uint64_t)sw * HR_COV_H > (uint64_t)sh * HR_COV_W) { dw = HR_COV_W; dh = (int)((int64_t)sh * HR_COV_W / sw); }
    else { dh = HR_COV_H; dw = (int)((int64_t)sw * HR_COV_H / sh); }
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    if (dw > HR_COV_W) dw = HR_COV_W;
    if (dh > HR_COV_H) dh = HR_COV_H;
    for (dy = 0; dy < dh; dy++) {
        int y0 = (int)((int64_t)dy * sh / dh), y1 = (int)((int64_t)(dy + 1) * sh / dh);
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > sh) y1 = sh;
        for (dx = 0; dx < dw; dx++) {
            int x0 = (int)((int64_t)dx * sw / dw), x1 = (int)((int64_t)(dx + 1) * sw / dw), xx, yy;
            uint32_t r = 0, g = 0, b = 0, cnt;
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > sw) x1 = sw;
            for (yy = y0; yy < y1; yy++)
                for (xx = x0; xx < x1; xx++) {
                    uint32_t p = src[(size_t)yy * sw + xx];
                    r += (p >> 16) & 255; g += (p >> 8) & 255; b += p & 255;
                }
            cnt = (uint32_t)((y1 - y0) * (x1 - x0));
            g_cov_pix[dy * HR_COV_W + dx] = 0xFF000000u | ((r / cnt) << 16) | ((g / cnt) << 8) | (b / cnt);
        }
    }
    g_cov_w = dw; g_cov_h = dh;
}

static void hr_cov_load(const char *romname)
{
    char base[ROM_NAMELEN], path[460];
    int i, found = -1;
    uint8_t *buf = NULL;
    size_t bs = 0;
    uint32_t *pix = NULL;
    int pw = 0, ph = 0;
    const char *er;
    hr_rom_base(romname, base, sizeof base);
    for (i = 0; i < g_cov_n && found < 0; i++) {
        size_t bl = strlen(base);
        if (strlen(g_cov_names[i]) == bl + 4 && hr_ieq(g_cov_names[i] + bl, ".png")) {
            char t[100];
            memcpy(t, g_cov_names[i], bl); t[bl] = 0;
            if (hr_ieq(t, base)) found = i;
        }
    }
    if (found < 0) { g_cov_state = 2; return; }
    snprintf(path, sizeof path, "%s/covers/%s", g_dir, g_cov_names[found]);
    if (!read_whole_file(path, &buf, &bs)) { g_cov_state = 3; g_cov_err = "NO PUDE LEER LA IMAGEN"; return; }
    if (bs > 16u * 1024u * 1024u) { free(buf); g_cov_state = 3; g_cov_err = "IMAGEN MUY GRANDE"; return; }
    er = hr_png_decode(buf, bs, &pix, &pw, &ph);
    free(buf);
    if (er) { g_cov_state = 3; g_cov_err = er; logf_("covers: %s: %s", path, er); return; }
    hr_cov_fit(pix, pw, ph);
    free(pix);
    g_cov_state = 1;
}

/* ---- pantallas ---- */
static void hr_bar(const char *text)
{
    hr_card(117, 566, HR_W - 234, 52, 14, 0);
    hr_text(HF_MS17, 640, 592, text, HC_TXT, "cm", 0);
}

static void hr_show_draw(const char *l1, const char *l2, const char *l3)
{
    char t[100];
    hr_begin();
    hr_logo(110);
    hr_card(340, 250, 600, 220, 24, 0);
    if (l1) { hr_fit(HF_OB19, l1, 540, t, sizeof t); hr_text(HF_OB19, 640, 322, t, HC_CY, "cm", 0); }
    if (l2) { hr_fit(HF_MS17, l2, 540, t, sizeof t); hr_text(HF_MS17, 640, 380, t, HC_TXT, "cm", 0); }
    if (l3) { hr_fit(HF_MS15, l3, 540, t, sizeof t); hr_text(HF_MS15, 640, 424, t, HC_DIM, "cm", 0); }
    hr_text(HF_OM14, 1160, 676, "V0.3.5", HC_DIM, "rm", 0);
}

static void hr_menu_draw(int sel, int has_rom, const char *rom_name)
{
    static const char *const names[6] = { "ELEGIR ROM", "CREAR SALA", "UNIRSE A SALA", "JUEGO LOCAL", "MULTIJUGADOR 2 VS 2", "OPCIONES" };
    static const char *const descs[6] = { "Busca un juego en tu carpeta de ROMs", "Crea una sala 1 vs 1 y comparte el código", "Entra a la sala de tu amigo con su código",
                                           "Juega en esta PS3, hasta 4 mandos con adaptador", "Dos jugadores por PS3 en línea", "Pantalla, volumen e información de red" };
    static const int icons[6] = { HI_CART, HI_PLUS, HI_LINK, HI_PAD, HI_FOUR, HI_GEAR };
    static const int cell[6][2] = { { 0, 0 }, { 0, 2 }, { 1, 2 }, { 0, 1 }, { 1, 1 }, { 1, 0 } };     /* v0.3: columna, fila de cada tarjeta (2 columnas x 3 filas) */
    int i, tw = 332, th = 100, gx = 20, gy = 12, x0 = (HR_W - 2 * 332 - 20) / 2, y0 = 244;
    char t[100];
    hr_begin_main();
    if (has_rom) {
        char nm[ROM_NAMELEN], fit[110];
        hr_rom_base(rom_name, nm, sizeof nm);
        snprintf(t, sizeof t, "ROM:  %s", nm);
        hr_fit(HF_MS15, t, 640, fit, sizeof fit);
        hr_text(HF_MS15, 640, 222, fit, HC_CY, "cm", 0);
    } else hr_text(HF_MS15, 640, 222, "ROM: ninguna (elige una)", HC_WARN, "cm", 0);
    for (i = 0; i < 6; i++) {
        int x = x0 + cell[i][0] * (tw + gx), y = y0 + cell[i][1] * (th + gy);
        int locked = !has_rom && i != 0 && i != 5, s = i == sel, nl, k;
        char ln[2][64];
        uint32_t ic = locked ? (s ? HC_LOCKS : HC_LOCK) : (s ? HC_CY : HC_DIM), tc = locked ? (s ? HC_LOCKS : HC_LOCK) : (s ? HC_WHITE : HC_SIL);
        hr_card(x, y, tw, th, 14, s);
        hr_icon(icons[i], x + 56, y + th / 2, ic);
        nl = hr_wrap(HF_OB15, names[i], tw - 124, ln, 2);
        for (k = 0; k < nl; k++) hr_text(HF_OB15, x + 106, y + th / 2 + (nl > 1 ? (k == 0 ? -13 : 13) : 0), ln[k], tc, "lm", 0);
    }
    hr_rect_a(0, 640, HR_W, 80, 0xFF03061Au, 190);
    hr_card(x0, 584, 2 * tw + gx, 44, 12, 0);
    hr_text(HF_MS15, 640, 606, !has_rom && sel != 0 && sel != 5 ? "Primero elige una ROM (ELEGIR ROM)" : descs[sel], HC_TXT, "cm", 0);
    {
        HrBtn bt[3] = { { 0, "ACEPTAR" }, { 1, "SALIR AL XMB" }, { 3, "IR A..." } };
        hr_btns(bt, 3, NULL);
    }
}

static void hr_menu4_draw(int sel)
{
    static const char *const names[2] = { "CREAR SALA 2 VS 2", "UNIRSE A SALA 2 VS 2" };
    int i;
    hr_begin();
    hr_head("MULTIJUGADOR 2 VS 2", "Dos jugadores por PS3, en línea");
    for (i = 0; i < 2; i++) {
        int x = 230 + i * 440, y = 240, s = i == sel;
        hr_card(x, y, 380, 190, 26, s);
        hr_icon(i == 0 ? HI_PLUS : HI_LINK, x + 190, y + 76, s ? HC_CY : HC_DIM);
        hr_text(s ? HF_OB17 : HF_OB15, x + 190, y + 152, names[i], s ? HC_WHITE : HC_SIL, "cm", 0);
    }
    hr_bar("El host usa los mandos 1 y 2; quien se une, el 3 y el 4");
    {
        HrBtn bt[2] = { { 0, "ACEPTAR" }, { 1, "VOLVER" } };
        hr_btns(bt, 2, NULL);
    }
}

static void hr_opt_draw(int sel)
{
    static const char *const labels[5] = { "PANTALLA", "VOLUMEN", "INFO DE RED EN PARTIDA", "CAPTURAS", "VOLVER" };
    static const char *const nets[3] = { "Solo al inicio (5 s)", "Siempre", "No mostrar" };
    static const char *const scr_desc[3] = { "Original: píxeles cuadrados, como siempre.", "4:3 real: la proporción de las TV de antes.", "16:9 estirada a pantalla ancha." };
    static const char *const net_desc[3] = { "Delay, FPS y trabas se ven los primeros 5 segundos.", "Delay, FPS y trabas en vivo, arriba a la izquierda.", "Solo sale el aviso rojo de desincronización." };
    int i, x0 = 120, y0 = 160, w = 760, h = 62, g = 10;
    char val[40], t[160];
    char lines[6][64];
    int nl;
    hr_begin();
    hr_head("OPCIONES", "Se guardan solas");
    for (i = 0; i < 5; i++) {
        int y = y0 + i * (h + g), s = i == sel;
        hr_card(x0, y, w, h, 14, s);
        hr_text(s ? HF_OB19 : HF_OM18, x0 + 34, y + h / 2, labels[i], s ? HC_WHITE : HC_SIL, "lm", 0);
        if (i == 0) hr_text(HF_MS17B, x0 + w - 30, y + h / 2, screen_names[g_screen], s ? HC_CY : HC_TXT, "rm", 0);
        else if (i == 1) {
            int bx = x0 + w - 30 - 240;
            snprintf(val, sizeof val, "%d %%", g_volume);
            hr_rr_fill(bx, y + h / 2 - 5, bx + 170, y + h / 2 + 5, 5, 0xFF1E285Au);
            if (g_volume > 0) hr_rr_fill(bx, y + h / 2 - 5, bx + 170 * g_volume / 100, y + h / 2 + 5, 5, HC_CY);
            hr_text(HF_MS17B, x0 + w - 30, y + h / 2, val, s ? HC_CY : HC_TXT, "rm", 0);
        } else if (i == 2) hr_text(HF_MS17B, x0 + w - 30, y + h / 2, nets[g_netinfo], s ? HC_CY : HC_TXT, "rm", 0);
        else if (i == 3) hr_text(HF_MS17B, x0 + w - 30, y + h / 2, "VER / BORRAR / USB", s ? HC_CY : HC_TXT, "rm", 0);
    }
    hr_card(920, 160, 240, 5 * (h + g) - g, 22, 0);
    hr_text(HF_OB17, 1040, 196, "CONSEJO", HC_CY, "cm", 0);
    if (sel == 0) snprintf(t, sizeof t, "%s", scr_desc[g_screen]);
    else if (sel == 1) snprintf(t, sizeof t, "%s", g_volume == 0 ? "Silencio." : "100 % es el volumen de siempre. En el menú no suena nada: se oye al jugar.");
    else if (sel == 2) snprintf(t, sizeof t, "%s", net_desc[g_netinfo]);
    else if (sel == 3) snprintf(t, sizeof t, "Las capturas se toman con L2 en partida. Aquí las ves, las borras o las copias a un USB.");
    else snprintf(t, sizeof t, "Vuelve al menú principal.");
    nl = hr_wrap(HF_MS15, t, 200, lines, 6);
    for (i = 0; i < nl; i++) hr_text(HF_MS15, 1040, 240 + i * 26, lines[i], HC_TXT, "cm", 0);
    if (sel < 3) { hr_text(HF_OM14, 1040, 384, "IZQ / DER", HC_DIM, "cm", 0); hr_text(HF_MS14, 1040, 408, "cambia el valor", HC_DIM, "cm", 0); }
    else if (sel == 3) { hr_text(HF_OM14, 1040, 420, "X", HC_DIM, "cm", 0); hr_text(HF_MS14, 1040, 444, "abre el visor", HC_DIM, "cm", 0); }
    {
        HrBtn bt[2] = { { 0, "ELEGIR" }, { 1, "VOLVER" } };
        hr_btns(bt, 2, NULL);
    }
}

/* v0.3.2: placa octogonal sin brillo (relleno 0 = sin relleno, lw 0 = sin linea) */
static void hr_oct(int x, int y, int w, int h, int c, uint32_t fill, uint32_t line, int lw)
{
    int dy;
    if (fill) {
        for (dy = 0; dy < h; dy++) {
            int inset = dy < c ? c - dy : (dy > h - c ? dy - (h - c) : 0);
            hr_rect(x + inset, y + dy, w - 2 * inset, 1, fill);
        }
    }
    if (!lw) return;
    hr_line(x + c, y, x + w - c, y, lw, line);
    hr_line(x + w - c, y, x + w, y + c, lw, line);
    hr_line(x + w, y + c, x + w, y + h - c, lw, line);
    hr_line(x + w, y + h - c, x + w - c, y + h, lw, line);
    hr_line(x + w - c, y + h, x + c, y + h, lw, line);
    hr_line(x + c, y + h, x, y + h - c, lw, line);
    hr_line(x, y + h - c, x, y + c, lw, line);
    hr_line(x, y + c, x + c, y, lw, line);
}

static uint32_t hr_mixc(uint32_t a, uint32_t b, int pa)      /* pa % de a sobre b */
{
    uint32_t r = (((a >> 16) & 255) * pa + ((b >> 16) & 255) * (100 - pa)) / 100;
    uint32_t g = (((a >> 8) & 255) * pa + ((b >> 8) & 255) * (100 - pa)) / 100;
    uint32_t bl = ((a & 255) * pa + (b & 255) * (100 - pa)) / 100;
    return 0xFF000000u | (r << 16) | (g << 8) | bl;
}

/* sistema segun la extension: etiqueta y color (MD azul, SMS rojo, GG verde) */
static const char *hr_rom_sys(int sys, uint32_t *col)
{
    if (sys == 2) { *col = 0xFFDC4646u; return "SMS"; }
    if (sys == 3) { *col = 0xFF3CBE8Cu; return "GG"; }
    if (sys == 4) { *col = 0xFFDC4646u; return "SG"; }
    *col = 0xFF3C8CFFu;
    return "MD";
}

static void hr_rom_draw(int sel, int top, int vis)
{
    enum { LX = 120, LW = 620, LH = 46, LG = 7, LY = 150 };
    int i, fx = 790, fy = 118, fw = 370, fh = 518, ax = 819, ay = 140, cy;
    char sub[96], t[200], fit[200], base[ROM_NAMELEN];
    hr_begin();
    snprintf(sub, sizeof sub, "USRDIR/roms  -  %d ROM%s  -  %d / %d", g_nroms, g_nroms == 1 ? "" : "s", g_nroms ? sel + 1 : 0, g_nroms);
    hr_head("ELEGIR ROM", sub);
    if (g_nroms == 0) {
        HrBtn bt[1] = { { 1, "VOLVER" } };
        hr_card(260, 190, 760, 280, 28, 0);
        hr_text(HF_OB19, 640, 268, "NO HAY ROMS EN LA CARPETA", HC_WHITE, "cm", 0);
        hr_text(HF_OB17, 640, 322, "MEGA00001/USRDIR/roms", HC_CY, "cm", 0);
        hr_text(HF_MS17, 640, 380, "Pon ahí tus ROMs (.md .bin .gen .sms .gg o .zip) y vuelve a entrar.", HC_TXT, "cm", 0);
        hr_btns(bt, 1, NULL);
        return;
    }
    for (i = 0; i < vis && top + i < g_nroms; i++) {
        int k = top + i, y = LY + i * (LH + LG), s = k == sel;
        int x0 = LX + (s ? 14 : 0), w = LW - (s ? 14 : 0), tw, nmw;
        uint32_t sc;
        const char *sys = hr_rom_sys(g_roms[k].sys, &sc);
        hr_card(x0, y, w, LH, 12, s);
        /* insignia con el numero */
        hr_oct(x0 + 8, y + 7, 40, LH - 14, 7, s ? HC_CY : 0xFF16225Au, 0, 0);
        snprintf(t, sizeof t, "%02d", (k + 1) % 100);
        hr_text(HF_OM14, x0 + 28, y + LH / 2, t, s ? 0xFF080C28u : 0xFF96AFEBu, "cm", 0);
        /* etiqueta del sistema */
        tw = 56;
        hr_oct(LX + LW - 8 - tw, y + 9, tw, LH - 18, 6, s ? sc : hr_mixc(sc, 0xFF090C28u, 28), sc, 1);
        hr_text(HF_OM14, LX + LW - 8 - tw / 2, y + LH / 2, sys, HC_WHITE, "cm", 0);
        /* nombre */
        nmw = (LX + LW - 8 - tw - 14) - (x0 + 64);
        hr_rom_base(g_roms[k].name, base, sizeof base);
        hr_fit(s ? HF_OB17 : HF_OM16, base, nmw, fit, sizeof fit);
        hr_text(s ? HF_OB17 : HF_OM16, x0 + 64, y + LH / 2, fit, s ? HC_WHITE : HC_SIL, "lm", 0);
    }
    if (g_nroms > vis) {                                            /* riel de desplazamiento segmentado */
        int seg = 10, a = top * seg / g_nroms, b = ((top + vis) * seg + g_nroms - 1) / g_nroms - 1;
        for (i = 0; i < seg; i++) {
            int yy = LY + i * ((vis * (LH + LG) - LG) / seg);
            hr_rect(752, yy, 5, (vis * (LH + LG) - LG) / seg - 8, (i >= a && i <= b) ? HC_CY : 0xFF1E2D64u);
        }
    }
    /* panel de la caratula: marco octogonal doble */
    hr_oct(fx, fy, fw, fh, 22, HC_CARD, HC_LINE, 2);
    hr_oct(fx + 8, fy + 8, fw - 16, fh - 16, 16, 0, 0xFF283C82u, 1);
    hr_rom_base(g_roms[sel].name, base, sizeof base);
    hr_rect(ax, ay, HR_COV_W, HR_COV_H, 0xFF02050Eu);
    if (g_cov_state == 1) {
        int px = ax + (HR_COV_W - g_cov_w) / 2, py = ay + (HR_COV_H - g_cov_h) / 2, yy, xx;
        for (yy = 0; yy < g_cov_h; yy++)
            for (xx = 0; xx < g_cov_w; xx++) g_hr[(py + yy) * HR_W + px + xx] = g_cov_pix[yy * HR_COV_W + xx];
    } else if (g_cov_state == 2) {
        hr_text(HF_OM16, ax + HR_COV_W / 2, ay + HR_COV_H / 2 - 22, "SIN CARÁTULA", HC_DIM, "cm", 0);
        hr_text(HF_MS13, ax + HR_COV_W / 2, ay + HR_COV_H / 2 + 6, "Pon un PNG de hasta 312 x 400 en", HC_DIM, "cm", 0);
        snprintf(t, sizeof t, "covers/%s.png", base);
        hr_fit(HF_MS13, t, HR_COV_W - 24, fit, sizeof fit);
        hr_text(HF_MS13, ax + HR_COV_W / 2, ay + HR_COV_H / 2 + 30, fit, HC_CY, "cm", 0);
    } else if (g_cov_state == 3) {
        hr_text(HF_OM14, ax + HR_COV_W / 2, ay + HR_COV_H / 2 - 8, "NO PUDE MOSTRARLA", HC_WARN, "cm", 0);
        hr_fit(HF_MS13, g_cov_err, 300, fit, sizeof fit);
        hr_text(HF_MS13, ax + HR_COV_W / 2, ay + HR_COV_H / 2 + 16, fit, HC_DIM, "cm", 0);
    }
    {   /* esquinas tipo mira alrededor de la caratula */
        int L = 26, o = 6, x1 = ax + HR_COV_W, y1 = ay + HR_COV_H;
        hr_line(ax - o, ay - o, ax - o + L, ay - o, 3, HC_CY);       hr_line(ax - o, ay - o, ax - o, ay - o + L, 3, HC_CY);
        hr_line(x1 + o, ay - o, x1 + o - L, ay - o, 3, HC_CY);       hr_line(x1 + o, ay - o, x1 + o, ay - o + L, 3, HC_CY);
        hr_line(ax - o, y1 + o, ax - o + L, y1 + o, 3, HC_CY);       hr_line(ax - o, y1 + o, ax - o, y1 + o - L, 3, HC_CY);
        hr_line(x1 + o, y1 + o, x1 + o - L, y1 + o, 3, HC_CY);       hr_line(x1 + o, y1 + o, x1 + o, y1 + o - L, 3, HC_CY);
    }
    /* placa con nombre, tamano y CRC */
    cy = ay + HR_COV_H + 20;
    hr_oct(812, cy, 326, 56, 12, HC_SEL, HC_CY, 2);
    hr_fit(HF_OB17, base, 296, fit, sizeof fit);
    hr_text(HF_OB17, 975, cy + 19, fit, HC_WHITE, "cm", 0);
    if (g_roms[sel].has_crc) snprintf(t, sizeof t, "%u KB  -  CRC %08X", (unsigned)((g_roms[sel].size + 512) / 1024), (unsigned)g_roms[sel].crc);
    else snprintf(t, sizeof t, "%u KB  -  CRC ........", (unsigned)((g_roms[sel].size + 512) / 1024));
    hr_text(HF_MS13, 975, cy + 42, t, HC_SIL, "cm", 0);
    {
        HrBtn bt[2] = { { 0, "JUGAR" }, { 1, "VOLVER" } };
        hr_btns(bt, 2, "IZQ / DER: saltar 10");
    }
}

static void hr_code_draw(const int *d, int pos, int saved)
{
    int i, x = 0, pitch = 56, total = 10 * pitch + 2 * 24, sx;
    char t[40];
    hr_begin();
    hr_head("UNIRSE A SALA", "Escribe el código del host");
    hr_card(190, 170, 900, 330, 28, 0);
    hr_text(HF_OM16, 640, 214, "CÓDIGO DE SALA", HC_DIM, "cm", 0);
    sx = 640 - total / 2;
    for (i = 0; i < 10; i++) {
        char c[2];
        int cx;
        c[0] = (char)('0' + d[i]); c[1] = 0;
        x = sx + i * pitch + (i >= 3 ? 24 : 0) + (i >= 6 ? 24 : 0);
        cx = x + pitch / 2 - 4;
        if (i == pos) {
            hr_rr_fill(x, 252, x + pitch - 8, 338, 8, HC_SEL);
            hr_tri(cx, 262, 10, 0, HC_CY);
            hr_tri(cx, 328, 10, 1, HC_CY);
        }
        hr_text(HF_CODE, cx, 296, c, i == pos ? HC_CY : HC_WHITE, "cm", 0);
        if (i == pos) hr_line(x + 4, 344, x + pitch - 12, 344, 3, HC_CY);
    }
    snprintf(t, sizeof t, "Dígito %d de 10", pos + 1);
    hr_text(HF_MS17, 640, 392, t, HC_TXT, "cm", 0);
    if (saved) hr_text(HF_MS15, 640, 432, "Último código usado (START: conectar)", 0xFF80FF80u, "cm", 0);
    else hr_text(HF_MS15, 640, 432, "ARRIBA / ABAJO cambia el dígito  -  IZQ / DER te mueve", HC_DIM, "cm", 0);
    {
        HrBtn bt[2] = { { 2, "CONECTAR" }, { 1, "CANCELAR" } };
        hr_btns(bt, 2, NULL);
    }
}

static void hr_host_draw(const char *code, const char *l2, const char *l3, uint32_t col3, int one)
{
    int i;
    char pc[24], t[80];
    const char *lab[4] = { "JUEGO", "RED", "PUERTO", "ESTADO" };
    char val[4][96];
    uint32_t vc[4];
    hr_begin();
    hr_head(one ? "SALA 1 VS 1" : "SALA 2 VS 2", one ? "Eres el anfitrión - mando 1" : "Eres el anfitrión - mandos 1 y 2");
    hr_card(260, 160, 760, 420, 28, 0);
    hr_text(HF_OM16, 640, 204, "CÓDIGO DE SALA", HC_DIM, "cm", 0);
    code_pretty(code, pc);
    hr_text(HF_CODE, 640, 270, pc, HC_CY, "cm", 0);
    hr_line(330, 326, 950, 326, 1, HC_LINE);
    if (g_rom) { hr_rom_base(g_rom_name, t, sizeof t); snprintf(val[0], sizeof val[0], "%s", t); } else snprintf(val[0], sizeof val[0], "-");
    snprintf(val[1], sizeof val[1], "%s", l3);
    snprintf(val[2], sizeof val[2], "%s", strncmp(l2, "PUERTO TCP ", 11) == 0 ? l2 + 11 : l2);
    if (one) snprintf(val[3], sizeof val[3], "Esperando a tu amigo...");
    else snprintf(val[3], sizeof val[3], "Esperando - adaptador: %s", adapter_names[g_adapter]);
    vc[0] = HC_WHITE; vc[1] = col3; vc[2] = HC_TXT; vc[3] = HC_TXT;
    for (i = 0; i < 4; i++) {
        char fit[100];
        int yy = 366 + i * 42;
        hr_text(HF_OM14, 330, yy, lab[i], HC_DIM, "lm", 0);
        hr_fit(HF_MS18, val[i], 440, fit, sizeof fit);
        hr_text(HF_MS18, 950, yy, fit, vc[i], "rm", 0);
    }
    hr_text(HF_MS15, 640, 548, one ? "Pasa este código a tu amigo para que pulse UNIRSE A SALA." : "Pasa el código a tu amigo.  TRIÁNGULO: cambia el adaptador de 4 mandos.", HC_DIM, "cm", 0);
    {
        HrBtn bt[1] = { { 1, "CERRAR SALA" } };
        hr_btns(bt, 1, NULL);
    }
}

/* ------------------------------------------------------------------ */
/* v0.3.5: visor de capturas (OPCIONES > CAPTURAS): lista + vista previa, ver en grande, borrar y copiar al USB          */
/* ------------------------------------------------------------------ */
#define SH_MAX   1000
#define SH_PW    432                          /* vista previa 16:9 */
#define SH_PH    243
static char     g_sh_names[SH_MAX][64];
static int      g_sh_n;
static uint32_t g_sh_pix[SH_PW * SH_PH];
static int      g_sh_pw, g_sh_ph, g_sh_iw, g_sh_ih, g_sh_state;   /* estado: 0 sin cargar, 1 lista, 3 fallo */
static long     g_sh_kb;
static const char *g_sh_err = "";

static char     g_sh_mark[SH_MAX];            /* v0.3.7: 1 = captura marcada (R1) */
static int sh_nmarks(void) { int i, n = 0; for (i = 0; i < g_sh_n; i++) if (g_sh_mark[i]) n++; return n; }
static int sh_cmp(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

static void shots_scan(void)
{
    char path[320];
    DIR *d;
    struct dirent *e;
    g_sh_n = 0;
    memset(g_sh_mark, 0, sizeof g_sh_mark);
    snprintf(path, sizeof path, "%s/screenshots", g_dir);
    d = opendir(path);
    if (!d) return;
    while ((e = readdir(d)) != NULL && g_sh_n < SH_MAX) {
        size_t n = strlen(e->d_name);
        if (n > 4 && n < sizeof g_sh_names[0] && hr_ieq(e->d_name + n - 4, ".png")) { memcpy(g_sh_names[g_sh_n], e->d_name, n + 1); g_sh_n++; }
    }
    closedir(d);
    qsort(g_sh_names, (size_t)g_sh_n, sizeof g_sh_names[0], sh_cmp);
    logf_("capturas: %d archivos .png en %s", g_sh_n, path);
}

/* escala src (sw x sh) para que quepa en mw x mh sin deformar (promedio de cada bloque); escribe en dst con ancho de fila 'pitch' */
static void sh_box_fit(const uint32_t *src, int sw, int sh, int mw, int mh, uint32_t *dst, int pitch, int *ow, int *oh)
{
    int dw, dh, dx, dy;
    if (sw <= mw && sh <= mh) { dw = sw; dh = sh; }
    else if ((int64_t)sw * mh > (int64_t)sh * mw) { dw = mw; dh = (int)((int64_t)sh * mw / sw); }
    else { dh = mh; dw = (int)((int64_t)sw * mh / sh); }
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    for (dy = 0; dy < dh; dy++) {
        int y0 = (int)((int64_t)dy * sh / dh), y1 = (int)((int64_t)(dy + 1) * sh / dh);
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > sh) y1 = sh;
        for (dx = 0; dx < dw; dx++) {
            int x0 = (int)((int64_t)dx * sw / dw), x1 = (int)((int64_t)(dx + 1) * sw / dw), xx, yy;
            uint32_t r = 0, g = 0, b = 0, cnt;
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > sw) x1 = sw;
            for (yy = y0; yy < y1; yy++)
                for (xx = x0; xx < x1; xx++) {
                    uint32_t p = src[(size_t)yy * sw + xx];
                    r += (p >> 16) & 255; g += (p >> 8) & 255; b += p & 255;
                }
            cnt = (uint32_t)((y1 - y0) * (x1 - x0));
            dst[(size_t)dy * pitch + dx] = 0xFF000000u | ((r / cnt) << 16) | ((g / cnt) << 8) | (b / cnt);
        }
    }
    *ow = dw; *oh = dh;
}

/* lee y decodifica la captura i (NULL = bien; *pix con malloc) */
static const char *shots_decode(int i, uint32_t **pix, int *w, int *h, long *kb)
{
    char path[420];
    uint8_t *buf = NULL;
    size_t bs = 0;
    const char *er;
    snprintf(path, sizeof path, "%s/screenshots/%s", g_dir, g_sh_names[i]);
    if (!read_whole_file(path, &buf, &bs)) return "NO PUDE LEER LA IMAGEN";
    if (kb) *kb = (long)((bs + 1023) / 1024);
    if (bs > 16u * 1024u * 1024u) { free(buf); return "IMAGEN MUY GRANDE"; }
    er = hr_png_decode(buf, bs, pix, w, h);
    free(buf);
    if (er) logf_("capturas: %s: %s", path, er);
    return er;
}

static void shots_preview(int i)
{
    uint32_t *pix = NULL;
    int w = 0, h = 0;
    g_sh_kb = 0;
    g_sh_err = shots_decode(i, &pix, &w, &h, &g_sh_kb);
    if (g_sh_err) { g_sh_state = 3; return; }
    sh_box_fit(pix, w, h, SH_PW, SH_PH, g_sh_pix, SH_PW, &g_sh_pw, &g_sh_ph);
    g_sh_iw = w; g_sh_ih = h;
    free(pix);
    g_sh_state = 1;
}

/* primer USB conectado (/dev_usb000 a /dev_usb007). En PC (pruebas) la carpeta NESNET_USBROOT. */
static int usb_find(char *out, size_t cap)
{
#ifdef NESNET_HOST
    const char *e = getenv("NESNET_USBROOT");
    DIR *d;
    if (!e) return 0;
    d = opendir(e);
    if (!d) return 0;
    closedir(d);
    snprintf(out, cap, "%s", e);
    return 1;
#else
    int k;
    for (k = 0; k < 8; k++) {
        char p[32];
        DIR *d;
        snprintf(p, sizeof p, "/dev_usb%03d", k);
        d = opendir(p);
        if (d) { closedir(d); snprintf(out, cap, "%s", p); return 1; }
    }
    return 0;
#endif
}

static int copy_file(const char *src, const char *dst)
{
    static uint8_t b[65536];
    FILE *fi = fopen(src, "rb"), *fo;
    size_t n;
    int ok = 1;
    if (!fi) return 0;
    fo = fopen(dst, "wb");
    if (!fo) { fclose(fi); return 0; }
    while ((n = fread(b, 1, sizeof b, fi)) > 0) if (fwrite(b, 1, n, fo) != n) { ok = 0; break; }
    if (ferror(fi)) ok = 0;
    fclose(fi);
    if (fclose(fo) != 0) ok = 0;
    if (!ok) remove(dst);
    return ok;
}

/* copia las capturas MARCADAS (o todas, si no hay ninguna marcada) a <USB>/MegaGenesis/screenshots. Escribe el resultado en l1/l2. */
static void shots_to_usb(char *l1, char *l2, size_t cap)
{
    char usb[300], dir[360], src[420], dst[460], t[64];
    int i, k = 0, total, ok = 0, bad = 0, only = sh_nmarks() > 0;
    total = only ? sh_nmarks() : g_sh_n;
    if (g_sh_n == 0) { snprintf(l1, cap, "NO HAY CAPTURAS PARA COPIAR"); l2[0] = 0; return; }
    if (!usb_find(usb, sizeof usb)) { snprintf(l1, cap, "NO ENCONTRÉ NINGÚN USB"); snprintf(l2, cap, "Conecta un USB (FAT32) y reintenta."); return; }
    snprintf(dir, sizeof dir, "%s/MegaGenesis", usb);
    mkdir(dir, 0777);
    snprintf(dir, sizeof dir, "%s/MegaGenesis/screenshots", usb);
    mkdir(dir, 0777);
    logf_("capturas: copiando %d (%s) al USB %s", total, only ? "marcadas" : "todas", dir);
    for (i = 0; i < g_sh_n && g_running; i++) {
        if (only && !g_sh_mark[i]) continue;
        pump();
        k++;
        snprintf(t, sizeof t, "%d / %d", k, total);
        ui_show("COPIANDO AL USB...", t, g_sh_names[i]);
        snprintf(src, sizeof src, "%s/screenshots/%s", g_dir, g_sh_names[i]);
        snprintf(dst, sizeof dst, "%s/%s", dir, g_sh_names[i]);
        if (copy_file(src, dst)) ok++; else { bad++; logf_("AVISO: capturas: no pude copiar %s a %s (errno=%d)", src, dst, errno); }
    }
    logf_("capturas: USB: %d copiadas, %d fallaron", ok, bad);
    if (bad == 0) snprintf(l1, cap, "%d CAPTURA%s COPIADA%s AL USB", ok, ok == 1 ? "" : "S", ok == 1 ? "" : "S");
    else snprintf(l1, cap, "COPIADAS %d, FALLARON %d", ok, bad);
    snprintf(l2, cap, "%s/MegaGenesis/screenshots", usb + (usb[0] == '/' ? 1 : 0));
}

static int g_sh_nobtn;                        /* 1 = hay una ventana encima: sus botones reemplazan a los de abajo */
static void hr_shots_btns(int full)
{
    if (g_sh_nobtn) return;
    if (full) {
        HrBtn bt[4] = { { 5, "MARCAR" }, { 3, "BORRAR" }, { 4, "COPIAR USB" }, { 1, "VOLVER" } };
        hr_btns(bt, 4, "IZQ / DER: otra");
    } else {
        HrBtn bt[5] = { { 0, "VER" }, { 5, "MARCAR" }, { 3, "BORRAR" }, { 4, "COPIAR USB" }, { 1, "VOLVER" } };
        hr_btns(bt, 5, NULL);
    }
}

/* ventana encima de lo que ya hay en g_hr: confirmar borrado (kind 1) o mensaje (kind 2) */
static int g_sh_deln;                         /* v0.3.7: cuantas capturas se van a borrar */
static void hr_shots_popup(int kind, const char *a, const char *b)
{
    char fit[120], q[80];
    hr_rect_a(0, 0, HR_W, HR_H, 0xFF000000u, 120);
    hr_card(340, 220, 600, 240, 26, 0);
    if (kind == 1) {
        if (g_sh_deln > 1) snprintf(q, sizeof q, "¿Borrar las %d capturas marcadas?", g_sh_deln);
        else snprintf(q, sizeof q, "¿Borrar esta captura?");
        hr_text(HF_OB19, 640, 286, q, HC_WHITE, "cm", 0);
        if (g_sh_deln > 1) snprintf(fit, sizeof fit, "%d capturas", g_sh_deln); else hr_fit(HF_MS17, a, 540, fit, sizeof fit);
        hr_text(HF_MS17, 640, 340, fit, HC_CY, "cm", 0);
        hr_text(HF_MS15, 640, 384, "No se puede deshacer", HC_WARN, "cm", 0);
        { HrBtn bt[2] = { { 0, "SÍ, BORRAR" }, { 1, "NO" } }; hr_btns(bt, 2, NULL); }
    } else {
        hr_fit(HF_OB19, a, 560, fit, sizeof fit);
        hr_text(HF_OB19, 640, 300, fit, HC_WHITE, "cm", 0);
        if (b && b[0]) { hr_fit(HF_MS15, b, 560, fit, sizeof fit); hr_text(HF_MS15, 640, 356, fit, HC_CY, "cm", 0); }
        { HrBtn bt[1] = { { 0, "ACEPTAR" } }; hr_btns(bt, 1, NULL); }
    }
}

static void hr_shots_draw(int sel, int top, int vis)
{
    int i, x0 = 120, y0 = 156, w = 500, h = 50, g = 6, fx = 660, fy = 156, fw = 500, fh = 8 * 56 - 6, ax = fx + 34, ay = fy + 30;
    char sub[96], t[160], fit[160];
    hr_begin();
    snprintf(sub, sizeof sub, "USRDIR/screenshots  -  %d captura%s  -  se toman con L2 en partida", g_sh_n, g_sh_n == 1 ? "" : "s");
    hr_head("CAPTURAS", sub);
    if (g_sh_n == 0) {
        HrBtn bt[1] = { { 1, "VOLVER" } };
        hr_card(260, 190, 760, 280, 28, 0);
        hr_text(HF_OB19, 640, 268, "TODAVÍA NO HAY CAPTURAS", HC_WHITE, "cm", 0);
        hr_text(HF_OB17, 640, 322, "L2 EN PARTIDA", HC_CY, "cm", 0);
        hr_text(HF_MS17, 640, 380, "Aprieta L2 en el mando 1 mientras juegas para tomar una.", HC_TXT, "cm", 0);
        hr_btns(bt, 1, NULL);
        return;
    }
    for (i = 0; i < vis && top + i < g_sh_n; i++) {
        int k = top + i, y = y0 + i * (h + g), s = k == sel;
        char nm[64];
        hr_card(x0, y, w, h, 12, s);
        hr_rom_base(g_sh_names[k], nm, sizeof nm);
        hr_fit(s ? HF_OB17 : HF_OM16, nm, w - 100, fit, sizeof fit);
        hr_text(s ? HF_OB17 : HF_OM16, x0 + 30, y + h / 2, fit, s ? HC_WHITE : HC_SIL, "lm", 0);
        if (g_sh_mark[k]) {                                                              /* v0.3.7: visto de marcada */
            int cx = x0 + w - 40, cy = y + h / 2;
            hr_line(cx - 9, cy, cx - 3, cy + 8, 4, HC_CY); hr_line(cx - 3, cy + 8, cx + 10, cy - 8, 4, HC_CY);
        }
    }
    if (top > 0) hr_tri(640, y0 + 14, 12, 0, HC_CY);
    if (top + vis < g_sh_n) hr_tri(640, y0 + vis * (h + g) - g - 14, 12, 1, HC_CY);
    hr_card(fx, fy, fw, fh, 22, 0);
    hr_rect(ax, ay, SH_PW, SH_PH, 0xFF000000u);
    if (g_sh_state == 1) {
        int px = ax + (SH_PW - g_sh_pw) / 2, py = ay + (SH_PH - g_sh_ph) / 2, yy;
        for (yy = 0; yy < g_sh_ph; yy++) memcpy(&g_hr[(py + yy) * HR_W + px], &g_sh_pix[yy * SH_PW], (size_t)g_sh_pw * 4);
    } else if (g_sh_state == 3) {
        hr_text(HF_OM14, ax + SH_PW / 2, ay + SH_PH / 2 - 8, "NO PUDE MOSTRARLA", HC_WARN, "cm", 0);
        hr_fit(HF_MS13, g_sh_err, SH_PW - 30, fit, sizeof fit);
        hr_text(HF_MS13, ax + SH_PW / 2, ay + SH_PH / 2 + 16, fit, HC_DIM, "cm", 0);
    } else hr_text(HF_MS14, ax + SH_PW / 2, ay + SH_PH / 2, "...", HC_DIM, "cm", 0);
    hr_fit(HF_OB17, g_sh_names[sel], fw - 40, fit, sizeof fit);
    hr_text(HF_OB17, fx + fw / 2, ay + SH_PH + 40, fit, HC_WHITE, "cm", 0);
    if (g_sh_state == 1) {
        snprintf(t, sizeof t, "%d x %d  -  %ld KB", g_sh_iw, g_sh_ih, g_sh_kb);
        hr_text(HF_MS14, fx + fw / 2, ay + SH_PH + 70, t, HC_DIM, "cm", 0);
    }
    { int nm = sh_nmarks();
      if (nm > 0) snprintf(t, sizeof t, "%d / %d   -   %d MARCADA%s", sel + 1, g_sh_n, nm, nm == 1 ? "" : "S");
      else snprintf(t, sizeof t, "%d / %d", sel + 1, g_sh_n);
      hr_text(HF_OM14, fx + fw / 2, ay + SH_PH + 98, t, HC_CY, "cm", 0); }
    if (g_sh_mark[sel]) hr_text(HF_OB17, fx + fw / 2, ay + SH_PH + 128, "MARCADA", HC_CY, "cm", 0);
    hr_shots_btns(0);
}

/* pantalla completa: la captura tal cual (si no cabe en 1280x720, reducida) */
static uint32_t *g_sh_full;
static int g_sh_fw, g_sh_fh;
static const char *g_sh_ferr;

static void shots_full_load(int i)
{
    uint32_t *pix = NULL;
    int w = 0, h = 0;
    free(g_sh_full); g_sh_full = NULL;
    g_sh_ferr = shots_decode(i, &pix, &w, &h, NULL);
    if (g_sh_ferr) return;
    g_sh_full = (uint32_t *)malloc((size_t)HR_W * HR_H * 4);
    if (!g_sh_full) { free(pix); g_sh_ferr = "SIN MEMORIA"; return; }
    sh_box_fit(pix, w, h, HR_W, HR_H, g_sh_full, HR_W, &g_sh_fw, &g_sh_fh);
    free(pix);
}

static void hr_shots_full_draw(int sel)
{
    char t[96];
    int y, px, py;
    memset(g_hr, 0, sizeof g_hr);
    g_hr_on = 1;
    if (g_sh_full) {
        px = (HR_W - g_sh_fw) / 2; py = (HR_H - g_sh_fh) / 2;
        for (y = 0; y < g_sh_fh; y++) memcpy(&g_hr[(py + y) * HR_W + px], &g_sh_full[(size_t)y * HR_W], (size_t)g_sh_fw * 4);
    } else {
        hr_text(HF_OB19, 640, 340, "NO PUDE MOSTRARLA", HC_WARN, "cm", 0);
        if (g_sh_ferr) hr_text(HF_MS15, 640, 380, g_sh_ferr, HC_DIM, "cm", 0);
    }
    hr_rect_a(0, 644, HR_W, 76, 0xFF000000u, 150);             /* franja para los botones */
    snprintf(t, sizeof t, "%d / %d   %s%s   (%d marcadas)", sel + 1, g_sh_n, g_sh_names[sel], g_sh_mark[sel] ? "   [MARCADA]" : "", sh_nmarks());
    hr_rect_a(0, 0, HR_W, 44, 0xFF000000u, 150);
    hr_text(HF_MS15, 640, 22, t, HC_SIL, "cm", 0);
    hr_shots_btns(1);
}

/* v0.3.7: prepara el borrado: las marcadas, o la actual si no hay ninguna. Devuelve el nombre a mostrar. */
static const char *sh_ask_delete(int sel)
{
    int i, nm = sh_nmarks();
    g_sh_deln = nm > 0 ? nm : 1;
    if (nm > 0) for (i = 0; i < g_sh_n; i++) if (g_sh_mark[i]) return g_sh_names[i];
    return g_sh_names[sel];
}

static void ui_shots_hr(void)
{
    enum { VIS = 8 };
    int sel, top = 0, last_sel = -1, hold = 0, full = 0, confirm = 0, msg = 0;
    char m1[96] = "", m2[96] = "";
    const char *dname = "";
    g_stage = "capturas";
    shots_scan();
    sel = g_sh_n > 0 ? g_sh_n - 1 : 0;                         /* empieza en la ultima (la mas nueva de la lista) */
    g_sh_state = 0;
    ui_prime();
    while (g_running) {
        uint16_t e;
        pump();
        e = ui_edges();
        if (msg) {
            if (e & (UI_OK | UI_CANCEL | UI_START)) msg = 0;
        } else if (confirm) {
            if (e & UI_OK) {
                char path[420];
                int i, bad = 0, done = 0, only = sh_nmarks() > 0;
                for (i = 0; i < g_sh_n; i++) {
                    if (only ? !g_sh_mark[i] : i != sel) continue;
                    snprintf(path, sizeof path, "%s/screenshots/%s", g_dir, g_sh_names[i]);
                    if (remove(path) == 0) { done++; logf_("capturas: borrada %s", path); }
                    else { bad++; logf_("AVISO: capturas: no pude borrar %s (errno=%d)", path, errno); }
                }
                shots_scan();                                  /* tambien quita las marcas */
                if (sel >= g_sh_n) sel = g_sh_n - 1;
                if (sel < 0) sel = 0;
                last_sel = -1;
                if (g_sh_n == 0) full = 0;
                else if (full) shots_full_load(sel);
                if (bad) { snprintf(m1, sizeof m1, "NO PUDE BORRAR %d CAPTURA%s", bad, bad == 1 ? "" : "S"); m2[0] = 0; msg = 1; }
                confirm = 0;
            } else if (e & UI_CANCEL) confirm = 0;
        } else if (full) {
            if (e & UI_CANCEL) { full = 0; free(g_sh_full); g_sh_full = NULL; last_sel = -1; }   /* al volver se carga la vista previa */
            else if (e & (UI_LEFT | UI_RIGHT | UI_UP | UI_DOWN)) {
                sel = (e & (UI_RIGHT | UI_DOWN)) ? (sel + 1) % g_sh_n : (sel + g_sh_n - 1) % g_sh_n;
                shots_full_load(sel);
            } else if (e & UI_R1) g_sh_mark[sel] = !g_sh_mark[sel];
            else if (e & UI_SQUARE) { dname = sh_ask_delete(sel); confirm = 1; }
            else if (e & UI_TRI) { shots_to_usb(m1, m2, sizeof m1); msg = 1; ui_prime(); }
        } else {
            if (e & UI_CANCEL) break;
            if (g_sh_n > 0) {
                if (e & UI_UP)    sel = (sel + g_sh_n - 1) % g_sh_n;
                if (e & UI_DOWN)  sel = (sel + 1) % g_sh_n;
                if (e & UI_LEFT)  sel = sel - 8 < 0 ? 0 : sel - 8;
                if (e & UI_RIGHT) sel = sel + 8 >= g_sh_n ? g_sh_n - 1 : sel + 8;
                if (e & (UI_OK | UI_START)) { full = 1; shots_full_load(sel); }
                else if (e & UI_R1) g_sh_mark[sel] = !g_sh_mark[sel];
                else if (e & UI_SQUARE) { dname = sh_ask_delete(sel); confirm = 1; }
                else if (e & UI_TRI) { shots_to_usb(m1, m2, sizeof m1); msg = 1; ui_prime(); }
            } else if (e & (UI_OK | UI_START)) break;
        }
        if (g_sh_n > 0) {
            if (sel < top) top = sel;
            if (sel >= top + VIS) top = sel - VIS + 1;
            if (top > 0 && top + VIS > g_sh_n) top = g_sh_n > VIS ? g_sh_n - VIS : 0;
            if (sel != last_sel) { last_sel = sel; hold = 0; g_sh_state = 0; }
            else if (hold < 1000) hold++;
            if (hold == 10 && !full) shots_preview(sel);          /* la vista previa se carga cuando el cursor se queda quieto */
        }
        g_sh_nobtn = confirm || msg;
        if (full && g_sh_n > 0) hr_shots_full_draw(sel); else hr_shots_draw(sel, top, VIS);
        g_sh_nobtn = 0;
        if (confirm) hr_shots_popup(1, dname, NULL);
        else if (msg) hr_shots_popup(2, m1, m2);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    free(g_sh_full); g_sh_full = NULL;
}

/* ------------------------------------------------------------------ */
/* v0.3.5: trucos (solo en SOLO; online siempre apagados)                                                                 */
/* USRDIR/cheats/<ROM sin extension>.cht (formato de RetroArch: cheatN_desc / cheatN_code / cheatN_enable)               */
/* o <ROM>.txt (una linea por truco: CODIGO descripcion; # = comentario). Varios codigos se unen con +.                  */
/* Codigos de Snes9x: Game Genie (XXXX-XXXX), Pro Action Replay (8 hex) y Gold Finger (14 hex).                          */
/* Lo activado se recuerda en cheats/<ROM>.on (numeros de los trucos activos).                                           */
/* ------------------------------------------------------------------ */
#define CHT_MAX   100
#define CHT_CODES 150                         /* tope del nucleo (MAX_CHEATS de Snes9x 2010) */
typedef struct { char desc[80]; char code[256]; int on, valid; } Cheat;
static Cheat g_cht[CHT_MAX];
static int   g_cht_n;
static char  g_cht_rom[ROM_NAMELEN];          /* ROM de la lista cargada */
static char  g_cht_file[100];                 /* archivo de trucos encontrado (solo el nombre) */
static char  g_cht_base[ROM_NAMELEN];

static int cht_hex(char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'); }

static int g_cht_md = 1;     /* v0.3.1: 1 = Mega Drive/Genesis, 0 = Master System / Game Gear / SG-1000 (cada familia usa otros formatos) */

/* v0.3.1: decide la familia con la cabecera de la ROM cargada ("SEGA" en 0x100 = Mega Drive; "TMR SEGA" = Master System/Game Gear) */
static int cht_family_md(void)
{
    const char *n = g_rom_name, *dot = strrchr(g_rom_name, '.');
    if (g_rom && g_romsz > 0x110 && (!memcmp(g_rom + 0x100, "SEGA", 4) || !memcmp(g_rom + 0x101, "SEGA", 4))) return 1;
    if (g_rom && g_romsz > 0x8000 && !memcmp(g_rom + 0x7FF0, "TMR SEGA", 8)) return 0;
    if (g_rom && g_romsz > 0x4000 && !memcmp(g_rom + 0x3FF0, "TMR SEGA", 8)) return 0;
    if (g_rom && g_romsz > 0x2000 && !memcmp(g_rom + 0x1FF0, "TMR SEGA", 8)) return 0;
    (void)n;
    if (dot && (hr_ieq(dot, ".sms") || hr_ieq(dot, ".gg") || hr_ieq(dot, ".sg"))) return 0;
    return 1;
}

static int cht_gg_ok(char c) { return c != 0 && strchr("ABCDEFGHJKLMNPRSTVWXYZ0123456789", c) != NULL; }

/* Deja el codigo como lo entiende Genesis Plus GX (mayusculas, sin espacios, conservando '-' y ':'). 1 = valido para esa familia.
 *  Mega Drive : Game Genie XXXX-XXXX, Action Replay XXXXXX:XXXX (tambien XXXXXXXXXX y XXXXXX:XX)
 *  SMS / GG   : Game Genie XXX-XXX-XXX o XXX-XXX, Action Replay XXXX-XXXX, Fusion RAM XXXX:XX, Fusion ROM XXXXXX:XX */
static int cht_norm(const char *in, char *out, size_t cap)
{
    size_t n = 0, i;
    int allhex = 1;
    for (; *in && n + 1 < cap; in++) {
        char c = *in;
        if (c == ' ' || c == '\t' || c == '\r') continue;
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        out[n++] = c;
    }
    out[n] = 0;
    for (i = 0; i < n; i++) if (!cht_hex(out[i])) allhex = 0;
    if (g_cht_md) {
        if (n == 9 && out[4] == '-') {                          /* Game Genie */
            for (i = 0; i < 9; i++) if (i != 4 && !cht_gg_ok(out[i])) return 0;
            return 1;
        }
        if (n == 10 && allhex) {                                /* Action Replay sin ':' -> se le pone */
            memmove(out + 7, out + 6, 4); out[6] = ':'; out[11] = 0;
            return 1;
        }
        if (n == 9 && out[6] == ':') {                          /* Action Replay con dato de 1 byte -> XXXXXX:00DD */
            for (i = 0; i < 9; i++) if (i != 6 && !cht_hex(out[i])) return 0;
            memmove(out + 9, out + 7, 3); out[7] = '0'; out[8] = '0'; out[11] = 0;
            return 1;
        }
        if (n == 11 && out[6] == ':') {                         /* Action Replay */
            for (i = 0; i < 11; i++) if (i != 6 && !cht_hex(out[i])) return 0;
            return 1;
        }
        return 0;
    }
    if ((n == 7 || n == 11) && out[3] == '-' && (n == 7 || out[7] == '-')) {     /* Game Genie */
        for (i = 0; i < n; i++) if (i != 3 && i != 7 && !cht_hex(out[i])) return 0;
        return 1;
    }
    if (n == 9 && out[4] == '-') {                              /* Action Replay */
        for (i = 0; i < 9; i++) if (i != 4 && !cht_hex(out[i])) return 0;
        return 1;
    }
    if (n == 7 && out[4] == ':') {                              /* Fusion RAM */
        for (i = 0; i < 7; i++) if (i != 4 && !cht_hex(out[i])) return 0;
        return 1;
    }
    if (n == 9 && out[6] == ':') {                              /* Fusion ROM */
        for (i = 0; i < 9; i++) if (i != 6 && !cht_hex(out[i])) return 0;
        return 1;
    }
    return 0;
}

/* revisa todos los codigos de un truco (unidos con +). Devuelve cuantos son (0 = alguno no vale). */
static int cht_check(const char *code)
{
    char part[64], nz[64];
    int cnt = 0;
    const char *p = code;
    while (*p) {
        size_t k = 0;
        while (*p == '+' || *p == ' ') p++;
        if (!*p) break;
        while (*p && *p != '+' && k + 1 < sizeof part) part[k++] = *p++;
        part[k] = 0;
        if (*p && *p != '+') return 0;                          /* codigo demasiado largo */
        if (!cht_norm(part, nz, sizeof nz)) return 0;
        cnt++;
    }
    return cnt;
}

static void cht_unquote(char *v)
{
    size_t n;
    while (*v == ' ' || *v == '\t') memmove(v, v + 1, strlen(v));
    n = strlen(v);
    while (n > 0 && (v[n - 1] == ' ' || v[n - 1] == '\t' || v[n - 1] == '\r' || v[n - 1] == '\n')) v[--n] = 0;
    if (n >= 2 && v[0] == '"' && v[n - 1] == '"') { memmove(v, v + 1, n - 2); v[n - 2] = 0; }
}

/* lee el texto 'buf' (termina en 0) como .cht (fmt 1) o .txt (fmt 0) */
static void cht_parse(char *buf, int fmt)
{
    char *line = buf;
    g_cht_n = 0;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        if (fmt == 1) {
            char *eq = strchr(line, '='), key[48];
            int idx;
            if (eq) {
                size_t kl = (size_t)(eq - line);
                char *v = eq + 1;
                if (kl >= sizeof key) kl = sizeof key - 1;
                memcpy(key, line, kl); key[kl] = 0;
                cht_unquote(key);
                cht_unquote(v);
                if (!strncmp(key, "cheat", 5) && key[5] >= '0' && key[5] <= '9') {
                    char *us;
                    idx = atoi(key + 5);
                    us = strchr(key, '_');
                    if (idx >= 0 && idx < CHT_MAX && us) {
                        Cheat *c = &g_cht[idx];
                        if (idx >= g_cht_n) { int j; for (j = g_cht_n; j <= idx; j++) memset(&g_cht[j], 0, sizeof g_cht[j]); g_cht_n = idx + 1; }
                        if (!strcmp(us, "_desc")) snprintf(c->desc, sizeof c->desc, "%s", v);
                        else if (!strcmp(us, "_code")) snprintf(c->code, sizeof c->code, "%s", v);
                        else if (!strcmp(us, "_enable")) c->on = !strcmp(v, "true") || !strcmp(v, "1");
                    }
                }
            }
        } else {
            char *p = line, *sp;
            while (*p == ' ' || *p == '\t') p++;
            if (*p && *p != '#' && *p != '\r' && g_cht_n < CHT_MAX) {
                Cheat *c = &g_cht[g_cht_n];
                memset(c, 0, sizeof *c);
                sp = p;
                while (*sp && *sp != ' ' && *sp != '\t' && *sp != '\r') sp++;
                snprintf(c->code, sizeof c->code, "%.*s", (int)(sp - p), p);
                snprintf(c->desc, sizeof c->desc, "%s", sp);
                cht_unquote(c->desc);
                g_cht_n++;
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    {
        int i;
        for (i = 0; i < g_cht_n; i++) {
            Cheat *c = &g_cht[i];
            c->valid = cht_check(c->code) > 0;
            if (!c->valid) c->on = 0;
            if (!c->desc[0]) snprintf(c->desc, sizeof c->desc, "%s", c->code[0] ? c->code : "(sin nombre)");
        }
    }
}

/* busca cheats/<base>.cht o .txt (sin importar mayusculas) y lo carga; luego lo activado de <base>.on */
static void cheats_load(void)
{
    char path[420];
    DIR *d;
    struct dirent *e;
    int fmt = -1, i;
    uint8_t *buf = NULL;
    size_t bs = 0;
    snprintf(g_cht_rom, sizeof g_cht_rom, "%s", g_rom_name);
    g_cht_md = cht_family_md();
    g_cht_n = 0; g_cht_file[0] = 0;
    hr_rom_base(g_rom_name, g_cht_base, sizeof g_cht_base);
    snprintf(path, sizeof path, "%s/cheats", g_dir);
    d = opendir(path);
    if (!d) { mkdir(path, 0777); logf_("trucos: carpeta creada: %s", path); return; }
    while ((e = readdir(d)) != NULL) {
        size_t n = strlen(e->d_name), bl = strlen(g_cht_base);
        if (n == bl + 4 && n < sizeof g_cht_file) {
            char t[ROM_NAMELEN];
            memcpy(t, e->d_name, bl); t[bl] = 0;
            if (!hr_ieq(t, g_cht_base)) continue;
            if (hr_ieq(e->d_name + bl, ".cht")) { fmt = 1; memcpy(g_cht_file, e->d_name, n + 1); }
            else if (hr_ieq(e->d_name + bl, ".txt") && fmt < 0) { fmt = 0; memcpy(g_cht_file, e->d_name, n + 1); }
        }
    }
    closedir(d);
    if (fmt < 0) { logf_("trucos: no hay cheats/%s.cht ni .txt", g_cht_base); return; }
    snprintf(path, sizeof path, "%s/cheats/%s", g_dir, g_cht_file);
    if (!read_whole_file(path, &buf, &bs) || bs > 1024u * 1024u) { free(buf); logf_("AVISO: trucos: no pude leer %s", path); g_cht_file[0] = 0; return; }
    {
        char *tx = (char *)malloc(bs + 1);
        if (!tx) { free(buf); return; }
        memcpy(tx, buf, bs); tx[bs] = 0;
        free(buf);
        cht_parse(tx, fmt);
        free(tx);
    }
    /* lo que el jugador dejo activado la ultima vez (si existe, manda sobre los _enable del archivo) */
    snprintf(path, sizeof path, "%s/cheats/%s.on", g_dir, g_cht_base);
    if (read_whole_file(path, &buf, &bs)) {
        char *tx = (char *)malloc(bs + 1);
        if (tx) {
            char *p = tx;
            memcpy(tx, buf, bs); tx[bs] = 0;
            for (i = 0; i < g_cht_n; i++) g_cht[i].on = 0;
            while (*p) {
                while (*p && (*p < '0' || *p > '9')) p++;
                if (!*p) break;
                i = atoi(p);
                if (i >= 0 && i < g_cht_n && g_cht[i].valid) g_cht[i].on = 1;
                while (*p >= '0' && *p <= '9') p++;
            }
            free(tx);
        }
        free(buf);
    }
    {
        int nv = 0, no = 0;
        for (i = 0; i < g_cht_n; i++) { nv += g_cht[i].valid; no += g_cht[i].on; }
        logf_("trucos: cheats/%s: %d trucos (%d validos, %d activos)", g_cht_file, g_cht_n, nv, no);
    }
}

static void cheats_save_on(void)
{
    char path[420], tmp[430];
    FILE *f;
    int i;
    if (!g_cht_n) return;
    snprintf(path, sizeof path, "%s/cheats/%s.on", g_dir, g_cht_base);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    f = fopen(tmp, "w");
    if (!f) { logf_("AVISO: trucos: no pude guardar %s", path); return; }
    fprintf(f, "# MegaGenesis: trucos activos (numeros de la lista de %s)\n", g_cht_file);
    for (i = 0; i < g_cht_n; i++) if (g_cht[i].on) fprintf(f, "%d\n", i);
    fclose(f);
    remove(path);
    rename(tmp, path);
}

/* pone en el nucleo los trucos activos (indices seguidos 0,1,2...: el nucleo los quiere seguidos). Devuelve cuantos codigos. */
static int cheats_apply(void)
{
    int i, idx = 0;
    if (g_cht_applied) { retro_cheat_reset(); g_cht_applied = 0; }
    for (i = 0; i < g_cht_n; i++) {
        const char *p = g_cht[i].code;
        if (!g_cht[i].on || !g_cht[i].valid) continue;
        while (*p && idx < CHT_CODES) {
            char part[64], nz[64];
            size_t k = 0;
            while (*p == '+' || *p == ' ') p++;
            if (!*p) break;
            while (*p && *p != '+' && k + 1 < sizeof part) part[k++] = *p++;
            part[k] = 0;
            if (cht_norm(part, nz, sizeof nz)) { retro_cheat_set((unsigned)idx, true, nz); idx++; }
        }
    }
    if (idx) g_cht_applied = 1;
    logf_("trucos: %d codigos puestos en el nucleo", idx);
    return idx;
}

static void cheats_session_start(void)
{
    int i, on = 0;
    cheats_load();
    for (i = 0; i < g_cht_n; i++) on += g_cht[i].on;
    if (on) { char t[48]; cheats_apply(); snprintf(t, sizeof t, "TRUCOS ACTIVOS: %d", on); toast(t); }
}

static void hr_cheats_draw(int sel, int top, int vis)
{
    int i, x0 = 120, y0 = 156, w = 1040, h = 50, g = 6, on = 0;
    char sub[160], fit[200];
    hr_begin();
    for (i = 0; i < g_cht_n; i++) on += g_cht[i].on;
    if (g_cht_file[0]) snprintf(sub, sizeof sub, "cheats/%s  -  %d truco%s  -  %d activo%s", g_cht_file, g_cht_n, g_cht_n == 1 ? "" : "s", on, on == 1 ? "" : "s");
    else snprintf(sub, sizeof sub, "Solo en SOLO: en online van apagados");
    hr_head("TRUCOS", sub);
    if (g_cht_n == 0) {
        HrBtn bt[1] = { { 1, "VOLVER" } };
        char t[160];
        hr_card(200, 190, 880, 300, 28, 0);
        hr_text(HF_OB19, 640, 256, "NO HAY TRUCOS PARA ESTE JUEGO", HC_WHITE, "cm", 0);
        snprintf(t, sizeof t, "cheats/%s.cht", g_cht_base);
        hr_fit(HF_OB17, t, 820, fit, sizeof fit);
        hr_text(HF_OB17, 640, 310, fit, HC_CY, "cm", 0);
        hr_text(HF_MS15, 640, 360, "Formato .cht de RetroArch (Sega), con el mismo nombre de la ROM.", HC_TXT, "cm", 0);
        hr_text(HF_MS15, 640, 392, "O un .txt con una línea por truco: CÓDIGO descripción", HC_TXT, "cm", 0);
        hr_text(HF_MS14, 640, 432, "Game Genie (XXXX-XXXX), Pro Action Replay (8 cifras) o Gold Finger", HC_DIM, "cm", 0);
        hr_btns(bt, 1, NULL);
        return;
    }
    for (i = 0; i < vis && top + i < g_cht_n; i++) {
        int k = top + i, y = y0 + i * (h + g), s = k == sel;
        Cheat *c = &g_cht[k];
        hr_card(x0, y, w, h, 12, s);
        hr_fit(s ? HF_OB17 : HF_OM16, c->desc, w - 260, fit, sizeof fit);
        hr_text(s ? HF_OB17 : HF_OM16, x0 + 30, y + h / 2, fit, !c->valid ? HC_LOCKS : s ? HC_WHITE : HC_SIL, "lm", 0);
        if (!c->valid) hr_text(HF_MS14, x0 + w - 30, y + h / 2, "CÓDIGO NO VÁLIDO", HC_WARN, "rm", 0);
        else hr_text(HF_OB17, x0 + w - 30, y + h / 2, c->on ? "ACTIVADO" : "NO", c->on ? HC_CY : HC_DIM, "rm", 0);
    }
    if (top > 0) hr_tri(1180, y0 + 14, 12, 0, HC_CY);
    if (top + vis < g_cht_n) hr_tri(1180, y0 + vis * (h + g) - g - 14, 12, 1, HC_CY);
    {
        HrBtn bt[2] = { { 0, "ACTIVAR / QUITAR" }, { 1, "VOLVER" } };
        hr_btns(bt, 2, "Se aplican al volver");
    }
}

/* lista de trucos (desde el menu R3, solo SOLO). Al volver se aplican y se guardan. note = resumen para el menu. */
static void cheats_menu(char *note, size_t cap)
{
    enum { VIS = 8 };
    int sel = 0, top = 0, changed = 0, i, on = 0;
    const char *st0 = g_stage;
    g_stage = "trucos";
    cheats_load();
    ui_prime();
    while (g_running) {
        uint16_t e;
        pump();
        e = ui_edges();
        if (e & UI_CANCEL) break;
        if (g_cht_n > 0) {
            if (e & UI_UP)    sel = (sel + g_cht_n - 1) % g_cht_n;
            if (e & UI_DOWN)  sel = (sel + 1) % g_cht_n;
            if (e & UI_LEFT)  sel = sel - 8 < 0 ? 0 : sel - 8;
            if (e & UI_RIGHT) sel = sel + 8 >= g_cht_n ? g_cht_n - 1 : sel + 8;
            if ((e & UI_OK) && g_cht[sel].valid) { g_cht[sel].on ^= 1; changed = 1; }
            if (sel < top) top = sel;
            if (sel >= top + VIS) top = sel - VIS + 1;
        } else if (e & (UI_OK | UI_START)) break;
        hr_cheats_draw(sel, top, VIS);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    for (i = 0; i < g_cht_n; i++) on += g_cht[i].on;
    note[0] = 0;
    if (changed) {
        cheats_save_on();
        cheats_apply();
        snprintf(note, cap, "TRUCOS ACTIVOS: %d", on);
    } else if (g_cht_n) snprintf(note, cap, "TRUCOS ACTIVOS: %d", on);
    g_stage = st0;
}

/* ---- pantallas con su propio bucle (se usan en lugar de las de siempre cuando hr_usable()) ---- */
/* v0.3.9: con pick_only = 1 (el host en plena partida online) NO se carga nada: deja nombre, CRC32 y tamano de la ROM elegida en
 * g_pick_* y devuelve 1; la partida sigue en marcha por debajo (ver gsw_ask_host). */
static int ui_rom_select_hr(int pick_only)
{
    enum { VIS = 9 };
    int sel = 0, top = 0, i, last_sel = -1, hold = 0;
    uint32_t ka = now_ms();
    g_stage = "elegir-rom";
    roms_scan();
    hr_cov_scan();
    g_cov_state = 0;
    for (i = 0; i < g_nroms; i++) if (g_rom_name[0] && !strcmp(g_roms[i].name, g_rom_name)) sel = i;
    while (g_running) {
        uint16_t e;
        pump();
        if (pick_only && g_net >= 0 && (uint32_t)(now_ms() - ka) >= 2000) {      /* "sigo aqui" cada 2 s: el otro lado espera mi entrada */
            Msg kp;
            memset(&kp, 0, sizeof kp);
            kp.type = M_PING;
            net_send(&kp);
            ka = now_ms();
        }
        e = ui_edges();
        if (e & UI_CANCEL) return 0;
        if (g_nroms > 0) {
            if (e & UI_UP)    sel = (sel + g_nroms - 1) % g_nroms;
            if (e & UI_DOWN)  sel = (sel + 1) % g_nroms;
            if (e & UI_LEFT)  sel = sel - 10 < 0 ? 0 : sel - 10;
            if (e & UI_RIGHT) sel = sel + 10 >= g_nroms ? g_nroms - 1 : sel + 10;
            if ((e & (UI_OK | UI_START)) && pick_only) {
                uint8_t *pb = NULL;
                size_t pbs = 0;
                char prp[420];
                snprintf(prp, sizeof prp, "%s/roms/%s", g_dir, g_roms[sel].name);
                if (read_rom_file(prp, &pb, &pbs, NULL, 0)) {
                    g_pick_crc = snes_crc(pb, pbs); g_pick_size = (uint32_t)pbs;
                    snprintf(g_pick_name, sizeof g_pick_name, "%s", g_roms[sel].name);
                    free(pb);
                    return 1;
                }
                ui_message("NO PUDE LEER LA ROM", g_roms[sel].name, 300);
            } else
            if (e & (UI_OK | UI_START)) {
                ui_show("CARGANDO ROM...", g_roms[sel].name, NULL);
                if (rom_load(sel)) {
                    snprintf(g_last_rom, sizeof g_last_rom, "%s", g_rom_name);
                    opts_save();
                    return 1;
                }
                ui_message(g_rom_why[0] ? g_rom_why : "NO PUDE LEER LA ROM", g_roms[sel].name, 300);
            }
            if (sel < top) top = sel;
            if (sel >= top + VIS) top = sel - VIS + 1;
            if (sel != last_sel) { last_sel = sel; hold = 0; g_cov_state = 0; }
            else if (hold < 1000) hold++;
            if (hold == 12) {
                if (!g_roms[sel].has_crc || !g_roms[sel].sys_sure) {
                    uint8_t *b = NULL;
                    size_t bs = 0;
                    char rp[420], inn[260];
                    inn[0] = 0;
                    snprintf(rp, sizeof rp, "%s/roms/%s", g_dir, g_roms[sel].name);
                    if (read_rom_file(rp, &b, &bs, inn, sizeof inn)) {
                        g_roms[sel].crc = snes_crc(b, bs); g_roms[sel].has_crc = 1;
                        g_roms[sel].sys_sure = sega_detect(b, bs, inn[0] ? inn : g_roms[sel].name, &g_roms[sel].sys);
                        free(b);
                    }
                }
                hr_cov_load(g_roms[sel].name);       /* la caratula se carga cuando el cursor se queda quieto (no al pasar rapido) */
            }
        }
        hr_rom_draw(sel, top, VIS);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    return 0;
}

static void ui_options_hr(void)
{
    int sel = 0;
    g_stage = "opciones";
    ui_prime();
    while (g_running) {
        uint16_t e;
        int dl = 0;
        pump();
        e = ui_edges();
        if (e & UI_UP)   sel = (sel + 4) % 5;
        if (e & UI_DOWN) sel = (sel + 1) % 5;
        if (e & UI_CANCEL) break;
        if (e & UI_LEFT) dl = -1;
        if (e & (UI_RIGHT | UI_OK)) dl = 1;
        if (sel == 4) { if (e & (UI_OK | UI_START)) break; }
        else if (sel == 3) { if (e & (UI_OK | UI_START)) { ui_shots_hr(); g_stage = "opciones"; ui_prime(); } }
        else if (dl) {
            if (sel == 0) g_screen = (g_screen + (dl > 0 ? 1 : 2)) % 3;
            else if (sel == 1) { g_volume += dl * 10; if (g_volume < 0) g_volume = 0; if (g_volume > 100) g_volume = 100; }
            else g_netinfo = (g_netinfo + (dl > 0 ? 1 : 2)) % 3;
            opts_save();
        }
        hr_opt_draw(sel);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    logf_("opciones: pantalla=%s volumen=%d info de red=%d", screen_names[g_screen], g_volume, g_netinfo);
}

static int ui_menu4_hr(void)
{
    int sel = 0;
    g_stage = "menu-2vs2";
    ui_prime();
    while (g_running) {
        uint16_t e;
        pump();
        e = ui_edges();
        if (e & (UI_LEFT | UI_UP | UI_RIGHT | UI_DOWN)) sel ^= 1;
        if (e & UI_CANCEL) return -1;
        if (e & (UI_OK | UI_START)) return sel == 0 ? MODE_HOST : MODE_JOIN;
        hr_menu4_draw(sel);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    return -1;
}


/* ---- IR A OTRO EMULADOR (cuadrado en el menu principal): lanza el EBOOT.BIN de otra app de Alex instalada en la PS3 ---- */
typedef struct { const char *id; const char *name; const char *sub; } GoApp;
static const GoApp g_goapps[6] = {
    { "NESN00001", "NESNET", "NES" }, { "SILV00001", "SILVERSKY", "SNES" }, { "KATA00001", "KATARI", "ATARI 2600" },
    { "ARCA00001", "ARCADE STATION", "ARCADE" }, { "MEGA00001", "MEGAGENESIS", "SEGA" }, { "NOVA00001", "NOVASYNC", "ARCHIVOS" }
};
static char g_goto_path[128];
static char g_goto_name[32];
static int go_root_stat(const char *id, char *out, size_t cap)
{
    struct stat st;
    const char *root = "/dev_hdd0/game";
#ifdef NESNET_HOST
    if (getenv("GOTO_ROOT")) root = getenv("GOTO_ROOT");
#endif
    snprintf(out, cap, "%s/%s/USRDIR/EBOOT.BIN", root, id);
    return stat(out, &st) == 0 && S_ISREG(st.st_mode);
}
/* llena idx[] con los indices de las otras apps instaladas; devuelve cuantas */
static int goto_scan(int *idx)
{
    int i, n = 0;
    char p[160];
    for (i = 0; i < 6; i++) {
        if (!strcmp(g_goapps[i].id, "MEGA00001")) continue;
        if (go_root_stat(g_goapps[i].id, p, sizeof p)) idx[n++] = i;
    }
    return n;
}
static void goto_choose(int appidx)
{
    go_root_stat(g_goapps[appidx].id, g_goto_path, sizeof g_goto_path);
    snprintf(g_goto_name, sizeof g_goto_name, "%s", g_goapps[appidx].name);
    logf_("ir a: %s (%s)", g_goapps[appidx].name, g_goto_path);
}
static void goto_launch(void)
{
#ifndef NESNET_HOST
    const char *argv[2];
    const char *envp[1];
    if (!g_goto_path[0]) return;
    argv[0] = g_goto_path; argv[1] = NULL; envp[0] = NULL;
    sysUtilUnregisterCallback(SYSUTIL_EVENT_SLOT0);
    sysProcessExitSpawn2(g_goto_path, argv, envp, NULL, 0, 1001, SYS_PROCESS_SPAWN_STACK_SIZE_1M);
    /* si llega aqui, no pudo abrirla: la app termina y vuelve al XMB como antes */
#endif
}

static void hr_goto_draw(const int *idx, int n, int sel)
{
    int i;
    HrBtn bt[2] = { { 0, "ABRIR" }, { 1, "VOLVER" } };
    HrBtn b0[1] = { { 1, "VOLVER" } };
    hr_begin();
    hr_head("IR A...", "Abre otra de tus apps");
    if (n == 0) {
        hr_card(260, 190, 760, 200, 28, 0);
        hr_text(HF_OB19, 640, 290, "NO HAY OTRAS APPS INSTALADAS", HC_WHITE, "cm", 0);
    }
    for (i = 0; i < n; i++) {
        int y = 170 + i * 78, s = i == sel;
        hr_card(330 + (s ? 14 : 0), y, 620 - (s ? 14 : 0), 66, 14, s);
        hr_text(s ? HF_OB17 : HF_OB15, 366 + (s ? 14 : 0), y + 33, g_goapps[idx[i]].name, s ? HC_WHITE : HC_SIL, "lm", 0);
        hr_text(HF_MS15, 930, y + 33, g_goapps[idx[i]].sub, s ? HC_CY : HC_TXT, "rm", 0);
    }
    hr_rect_a(0, 640, HR_W, 80, 0xFF03061Au, 190);
    if (n) hr_btns(bt, 2, NULL); else hr_btns(b0, 1, NULL);
}

/* menu "IR A...": 1 = eligio una app (queda en g_goto_path y hay que salir), 0 = volvio */
static int goto_pick(void)
{
    int idx[6], n = goto_scan(idx), sel = 0;
    g_stage = "ir-a";
    ui_prime();
    while (g_running) {
        uint16_t e;
        pump();
        e = ui_edges();
        if (n > 0 && (e & UI_UP))   sel = (sel + n - 1) % n;
        if (n > 0 && (e & UI_DOWN)) sel = (sel + 1) % n;
        if (e & UI_CANCEL) return 0;
        if (n > 0 && (e & (UI_OK | UI_START))) { goto_choose(idx[sel]); return 1; }
        hr_goto_draw(idx, n, sel);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    return 0;
}

static int ui_menu_hr(void)
{
    static const int modes6[6] = { MODE_ROM, MODE_HOST1, MODE_JOIN1, MODE_SOLO, -2, MODE_OPT };
    static const int from_old[7] = { 0, 3, 1, 2, 4, 4, 5 };      /* orden de la lista vieja -> tarjeta */
    static const int to_old[6] = { 0, 2, 3, 1, 4, 6 };           /* tarjeta -> orden de la lista vieja (g_menu_sel) */
    int sel = from_old[(g_menu_sel >= 0 && g_menu_sel < 7) ? g_menu_sel : 0];
    g_stage = "menu";
    ui_prime();
    while (g_running) {
        uint16_t e;
        pump();
        e = ui_edges();
        if (e & (UI_LEFT | UI_RIGHT | UI_UP | UI_DOWN)) {            /* v0.3: 2 columnas x 3 filas */
            static const int grid[3][2] = { { 0, 5 }, { 3, 4 }, { 1, 2 } };
            int gr = 0, gc = 0, ga, gb;
            for (ga = 0; ga < 3; ga++) for (gb = 0; gb < 2; gb++) if (grid[ga][gb] == sel) { gr = ga; gc = gb; }
            if (e & (UI_LEFT | UI_RIGHT)) gc ^= 1;
            if (e & UI_UP) gr = (gr + 2) % 3;
            if (e & UI_DOWN) gr = (gr + 1) % 3;
            sel = grid[gr][gc];
        }
        g_menu_sel = to_old[sel];
        if (e & UI_SQUARE) {
            if (goto_pick()) { g_running = 0; return -1; }
            ui_prime();
            g_stage = "menu";
        }
        if (e & UI_CANCEL) {
            logf_("salida al XMB pedida con O en el menu principal");
            g_running = 0;
            return -1;
        }
        if (e & (UI_OK | UI_START)) {
            if (modes6[sel] != MODE_ROM && modes6[sel] != MODE_OPT && !g_rom) ui_message("PRIMERO ELIGE UNA ROM", "OPCION: ELEGIR ROM", 120);
            else if (modes6[sel] == -2) {
                int m = ui_menu4_hr();
                if (m >= 0) { g_menu_sel = m == MODE_HOST ? 4 : 5; return m; }
                ui_prime();
                g_stage = "menu";
            } else return modes6[sel];
        }
        hr_menu_draw(sel, g_rom != NULL, g_rom_name);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    return -1;
}

static void ui_show(const char *l1, const char *l2, const char *l3)
{
    if (hr_usable()) { hr_show_draw(l1, l2, l3); present(); return; }
    ui_clear();
    ui_center(20, "MEGAGENESIS V0.3.5", 2, 0xFFFFD040);
    if (l1) ui_center(90, l1, 1, 0xFFFFFFFF);
    if (l2) ui_center(110, l2, 1, 0xFFC0C0FF);
    if (l3) ui_center(130, l3, 1, 0xFFC0C0FF);
    present();
}

static void ui_message(const char *l1, const char *l2, int frames)
{
    int i;
    for (i = 0; i < frames && g_running; i++) {
        uint16_t e;
        pump();
        ui_show(l1, l2, NULL);
        e = ui_edges();
        if (i > 60 && (e & (UI_OK | UI_CANCEL | UI_START))) break;   /* ~1 s minimo en pantalla */
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
}

/* Copia 'src' en 'dst' (cap bytes) acortando con "..." si no cabe en 'maxc' caracteres */
static void fit_name(char *dst, size_t cap, const char *src, int maxc)
{
    size_t n = strlen(src);
    if ((int)n <= maxc && n < cap) { snprintf(dst, cap, "%s", src); return; }
    if ((size_t)maxc >= cap) maxc = (int)cap - 1;
    memcpy(dst, src, (size_t)maxc);
    dst[maxc] = 0;
    if (maxc >= 3) { dst[maxc - 3] = '.'; dst[maxc - 2] = '.'; dst[maxc - 1] = '.'; }
}

/* Selector de ROM: lista de USRDIR/roms. 1 = eligio y cargo una ROM, 0 = volvio sin elegir */
static int ui_rom_select(int pick_only)
{
    enum { VIS = 9 };
    if (hr_usable()) return ui_rom_select_hr(pick_only);
    int sel = 0, top = 0, i, last_sel = -1, hold = 0;
    uint32_t ka = now_ms();
    g_stage = "elegir-rom";
    roms_scan();
    for (i = 0; i < g_nroms; i++) if (g_rom_name[0] && !strcmp(g_roms[i].name, g_rom_name)) sel = i;
    while (g_running) {
        uint16_t e;
        char line[64], nm[48];
        pump();
        if (pick_only && g_net >= 0 && (uint32_t)(now_ms() - ka) >= 2000) {      /* "sigo aqui" cada 2 s: el otro lado espera mi entrada */
            Msg kp;
            memset(&kp, 0, sizeof kp);
            kp.type = M_PING;
            net_send(&kp);
            ka = now_ms();
        }
        e = ui_edges();
        if (e & UI_CANCEL) return 0;
        if (g_nroms > 0) {
            if (e & UI_UP)    sel = (sel + g_nroms - 1) % g_nroms;
            if (e & UI_DOWN)  sel = (sel + 1) % g_nroms;
            if (e & UI_LEFT)  sel = sel - 10 < 0 ? 0 : sel - 10;
            if (e & UI_RIGHT) sel = sel + 10 >= g_nroms ? g_nroms - 1 : sel + 10;
            if ((e & (UI_OK | UI_START)) && pick_only) {
                uint8_t *pb = NULL;
                size_t pbs = 0;
                char prp[420];
                snprintf(prp, sizeof prp, "%s/roms/%s", g_dir, g_roms[sel].name);
                if (read_rom_file(prp, &pb, &pbs, NULL, 0)) {
                    g_pick_crc = snes_crc(pb, pbs); g_pick_size = (uint32_t)pbs;
                    snprintf(g_pick_name, sizeof g_pick_name, "%s", g_roms[sel].name);
                    free(pb);
                    return 1;
                }
                ui_message("NO PUDE LEER LA ROM", g_roms[sel].name, 300);
            } else
            if (e & (UI_OK | UI_START)) {
                ui_show("CARGANDO ROM...", g_roms[sel].name, NULL);
                if (rom_load(sel)) {
                    snprintf(g_last_rom, sizeof g_last_rom, "%s", g_rom_name);     /* v1.9: la recuerda para la proxima vez */
                    opts_save();
                    return 1;
                }
                ui_message(g_rom_why[0] ? g_rom_why : "NO PUDE LEER LA ROM", g_roms[sel].name, 300);
            }
            if (sel < top) top = sel;
            if (sel >= top + VIS) top = sel - VIS + 1;
            /* v1.9: el CRC32 se calcula cuando el cursor se queda ~0,2 s sobre una ROM (no al pasar rapido) */
            if (sel != last_sel) { last_sel = sel; hold = 0; }
            else if (hold < 1000) hold++;
            if (hold == 12 && !g_roms[sel].has_crc) {
                uint8_t *b = NULL;
                size_t bs = 0;
                char rp[420], inn[260];
                inn[0] = 0;
                snprintf(rp, sizeof rp, "%s/roms/%s", g_dir, g_roms[sel].name);
                if (read_rom_file(rp, &b, &bs, inn, sizeof inn)) {
                    g_roms[sel].crc = snes_crc(b, bs); g_roms[sel].has_crc = 1;
                    g_roms[sel].sys_sure = sega_detect(b, bs, inn[0] ? inn : g_roms[sel].name, &g_roms[sel].sys);
                    free(b);
                }
            }
        }
        ui_clear();
        ui_center(14, "ELEGIR ROM", 2, 0xFFFFD040);
        if (g_nroms == 0) {
            ui_center(80, "NO HAY ROMS EN LA CARPETA:", 1, 0xFFFFFFFF);
            ui_center(100, "MEGA00001/USRDIR/ROMS", 1, 0xFFC0C0FF);
            ui_center(124, "PON AHI TUS ROMS (.SFC O .SMC)", 1, 0xFFC0C0FF);
            ui_center(140, "Y VUELVE A ENTRAR AQUI", 1, 0xFFC0C0FF);
        } else {
            snprintf(line, sizeof line, "%d / %d", sel + 1, g_nroms);
            ui_center(38, line, 1, 0xFFC0C0FF);
            for (i = 0; i < VIS && top + i < g_nroms; i++) {
                int k = top + i;
                fit_name(nm, sizeof nm, g_roms[k].name, 38);
                snprintf(line, sizeof line, "%s %s", k == sel ? ">" : " ", nm);
                ui_text(8, 52 + i * 12, line, 1, k == sel ? 0xFFFFFFFF : 0xFF8080A0);
            }
            if (top > 0)              ui_text(244, 52, "^", 1, 0xFFC0C0FF);
            if (top + VIS < g_nroms)  ui_text(244, 52 + (VIS - 1) * 12, "V", 1, 0xFFC0C0FF);
            {
                /* v1.9: nombre completo de la ROM marcada (hasta 2 lineas de 40 letras), tamano y CRC32 */
                const char *full = g_roms[sel].name;
                size_t fl = strlen(full);
                char l1[48], l2[48], l3[64], crc[12];
                snprintf(l1, sizeof l1, "%.40s", full);
                if (fl > 40) fit_name(l2, sizeof l2, full + 40, 40); else l2[0] = 0;
                if (g_roms[sel].has_crc) snprintf(crc, sizeof crc, "%08X", (unsigned)g_roms[sel].crc); else snprintf(crc, sizeof crc, "........");
                snprintf(l3, sizeof l3, "%u KB    CRC32 %s", (unsigned)((g_roms[sel].size + 512) / 1024), crc);
                ui_text(8, 164, l1, 1, 0xFFFFD040);
                if (l2[0]) ui_text(8, 175, l2, 1, 0xFFFFD040);
                ui_text(8, 188, l3, 1, 0xFFC0C0FF);
            }
        }
        if (g_nroms) ui_center(204, "IZQ/DER: SALTAR 10", 1, 0xFF8080A0);
        ui_center(218, g_nroms ? "X: ELEGIR   O: VOLVER" : "O: VOLVER", 1, 0xFF8080A0);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    return 0;
}

/* v1.8.2: OPCIONES > PANTALLA. El modo se aplica en el acto al mover el cursor (esta misma pantalla ya sale con el modo elegido) */
static void ui_opt_screen(void)
{
    static const char *desc[3] = { "PIXELES CUADRADOS (COMO SIEMPRE)", "PROPORCION DE TV 4:3", "ESTIRADA A PANTALLA ANCHA 16:9" };
    int i;
    g_stage = "opciones-pantalla";
    ui_prime();
    while (g_running) {
        uint16_t e;
        pump();
        e = ui_edges();
        if (e & UI_UP)   { g_screen = (g_screen + 2) % 3; opts_save(); }
        if (e & UI_DOWN) { g_screen = (g_screen + 1) % 3; opts_save(); }
        if (e & (UI_OK | UI_CANCEL | UI_START)) break;
        ui_clear();
        ui_center(20, "PANTALLA", 2, 0xFFFFD040);
        ui_center(46, "SOLO CAMBIA LA IMAGEN DEL JUEGO", 1, 0xFFC0C0FF);
        for (i = 0; i < 3; i++) {
            char line[48];
            snprintf(line, sizeof line, "%s %s", i == g_screen ? ">" : " ", screen_names[i]);
            ui_center(78 + i * 22, line, 1, i == g_screen ? 0xFFFFFFFF : 0xFF8080A0);
        }
        ui_center(150, desc[g_screen], 1, 0xFF80FF80);
        if (!g_cfg.render) ui_center(170, "AVISO: EL MODO GPU NO USA ESTO", 1, 0xFFFFC040);
        ui_center(200, "ARRIBA/ABAJO: ELEGIR", 1, 0xFF8080A0);
        ui_center(214, "X / O: VOLVER", 1, 0xFF8080A0);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    logf_("opciones: pantalla = %s", screen_names[g_screen]);
}

/* v1.8.2: OPCIONES > MANDOS > MANDO n: un boton de la PS3 por cada boton del NES, y turbo A / turbo B.
 * IZQ/DER cambia el boton de la fila marcada y SALTA los que ya usa otra fila (no mueve botones ajenos). */


/* v1.9: OPCIONES > SONIDO (volumen 0 a 100, de 10 en 10; se guarda solo). En el menu no suena nada: se oye al jugar. */
static void ui_opt_sound(void)
{
    int i;
    g_stage = "opciones-sonido";
    ui_prime();
    while (g_running) {
        uint16_t e;
        char line[48], bar[16];
        pump();
        e = ui_edges();
        if (e & (UI_LEFT | UI_DOWN))  { g_volume = g_volume - 10 < 0 ? 0 : g_volume - 10; opts_save(); }
        if (e & (UI_RIGHT | UI_UP))   { g_volume = g_volume + 10 > 100 ? 100 : g_volume + 10; opts_save(); }
        if (e & (UI_OK | UI_CANCEL | UI_START)) break;
        ui_clear();
        ui_center(20, "SONIDO", 2, 0xFFFFD040);
        snprintf(line, sizeof line, "VOLUMEN  %d%%", g_volume);
        ui_center(76, line, 2, 0xFFFFFFFF);
        for (i = 0; i < 10; i++) bar[i] = (char)(i < g_volume / 10 ? '#' : '-');
        bar[10] = 0;
        ui_center(108, bar, 2, 0xFF80FF80);
        ui_center(140, g_volume == 0 ? "SILENCIO" : "100% ES EL VOLUMEN DE SIEMPRE", 1, 0xFFC0C0FF);
        if (!g_cfg.audio) ui_center(158, "AVISO: SONIDO APAGADO (R2 AL ABRIR)", 1, 0xFFFFC040);
        ui_center(190, "IZQ/DER: BAJAR / SUBIR", 1, 0xFF8080A0);
        ui_center(204, "X / O: VOLVER", 1, 0xFF8080A0);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    logf_("opciones: volumen = %d", g_volume);
}

/* v1.9: OPCIONES > INFO DE RED: que se ve arriba a la izquierda durante una partida online (no cambia la red, solo lo que se dibuja) */
static void ui_opt_netinfo(void)
{
    static const char *names[3] = { "SOLO AL INICIO (5 S)", "SIEMPRE", "NO MOSTRAR" };
    static const char *desc[3] = { "COMO HASTA AHORA", "DELAY, FPS Y TRABAS EN VIVO", "SOLO SALE EL AVISO ROJO DE DESYNC" };
    int i;
    g_stage = "opciones-info-red";
    ui_prime();
    while (g_running) {
        uint16_t e;
        pump();
        e = ui_edges();
        if (e & UI_UP)   { g_netinfo = (g_netinfo + 2) % 3; opts_save(); }
        if (e & UI_DOWN) { g_netinfo = (g_netinfo + 1) % 3; opts_save(); }
        if (e & (UI_OK | UI_CANCEL | UI_START)) break;
        ui_clear();
        ui_center(20, "INFO DE RED", 2, 0xFFFFD040);
        ui_center(46, "EN PARTIDA ONLINE (ARRIBA A LA IZQUIERDA)", 1, 0xFFC0C0FF);
        for (i = 0; i < 3; i++) {
            char line[48];
            snprintf(line, sizeof line, "%s %s", i == g_netinfo ? ">" : " ", names[i]);
            ui_center(84 + i * 22, line, 1, i == g_netinfo ? 0xFFFFFFFF : 0xFF8080A0);
        }
        ui_center(156, desc[g_netinfo], 1, 0xFF80FF80);
        ui_center(176, "DELAY = CUADROS DE ESPERA (1 CUADRO = 17 MS)", 1, 0xFF8080A0);
        ui_center(190, "TRABAS = CUADROS LENTOS EN EL ULTIMO SEGUNDO", 1, 0xFF8080A0);
        ui_center(210, "ARRIBA/ABAJO   X / O: VOLVER", 1, 0xFF8080A0);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    logf_("opciones: info de red = %d", g_netinfo);
}

static void ui_options(void)
{
    if (hr_usable()) { ui_options_hr(); return; }
    static const char *items[4] = { "PANTALLA", "SONIDO (VOLUMEN)", "INFO DE RED EN PARTIDA", "VOLVER" };
    int sel = 0, i;
    g_stage = "opciones";
    ui_prime();
    while (g_running) {
        uint16_t e;
        pump();
        e = ui_edges();
        if (e & UI_UP)   sel = (sel + 3) % 4;
        if (e & UI_DOWN) sel = (sel + 1) % 4;
        if (e & UI_CANCEL) break;
        if (e & (UI_OK | UI_START)) {
            if (sel == 0) { ui_opt_screen(); ui_prime(); g_stage = "opciones"; }
            else if (sel == 1) { ui_opt_sound(); ui_prime(); g_stage = "opciones"; }
            else if (sel == 2) { ui_opt_netinfo(); ui_prime(); g_stage = "opciones"; }
            else break;
        }
        ui_clear();
        ui_center(20, "OPCIONES", 2, 0xFFFFD040);
        ui_center(46, "SE GUARDAN SOLAS", 1, 0xFFC0C0FF);
        for (i = 0; i < 4; i++) {
            char line[40];
            snprintf(line, sizeof line, "%s %s", i == sel ? ">" : " ", items[i]);
            ui_center(76 + i * 20, line, 1, i == sel ? 0xFFFFFFFF : 0xFF8080A0);
        }
        ui_center(200, "ARRIBA/ABAJO + X", 1, 0xFF8080A0);
        ui_center(214, "O: VOLVER", 1, 0xFF8080A0);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
}

static int ui_menu(void)
{
    static const char *items[7] = { "ELEGIR ROM", "JUEGO LOCAL", "CREAR SALA 1 VS 1 (HOST)", "UNIRSE A SALA 1 VS 1",
                                    "CREAR SALA 2 VS 2 (HOST)", "UNIRSE A SALA 2 VS 2", "OPCIONES" };
    static const int modes[7] = { MODE_ROM, MODE_SOLO, MODE_HOST1, MODE_JOIN1, MODE_HOST, MODE_JOIN, MODE_OPT };   /* mismo orden que items */
    int i;
    if (hr_usable()) return ui_menu_hr();
    g_stage = "menu";
    ui_prime();
    while (g_running) {
        uint16_t e;
        char l[80], nm[48];
        pump();
        e = ui_edges();
        if (e & UI_UP)   g_menu_sel = (g_menu_sel + 6) % 7;
        if (e & UI_DOWN) g_menu_sel = (g_menu_sel + 1) % 7;
        if (e & UI_CANCEL) {
            /* v0.2.8: O en el menu principal sale al XMB, sin confirmar (igual que la salida del sistema: g_running = 0) */
            logf_("salida al XMB pedida con O en el menu principal");
            g_running = 0;
            return -1;
        }
        if (e & (UI_OK | UI_START)) {
            /* sin ROM elegida el juego queda en stand-by: solo se puede entrar a ELEGIR ROM y a OPCIONES */
            if (modes[g_menu_sel] != MODE_ROM && modes[g_menu_sel] != MODE_OPT && !g_rom) ui_message("PRIMERO ELIGE UNA ROM", "OPCION: ELEGIR ROM", 120);
            else return modes[g_menu_sel];
        }
        ui_clear();
        ui_center(20, "MEGAGENESIS V0.3.5", 2, 0xFFFFD040);
        ui_center(46, "SEGA CON NETPLAY PARA PS3", 1, 0xFFC0C0FF);
        if (g_rom) {
            fit_name(nm, sizeof nm, g_rom_name, 34);
            snprintf(l, sizeof l, "ROM: %s", nm);
            ui_center(66, l, 1, 0xFF80FF80);
        } else {
            ui_center(66, "ROM: NINGUNA (ELIGE UNA)", 1, 0xFFFFC040);
        }
        for (i = 0; i < 7; i++) {
            char line[40];
            uint32_t col = i == g_menu_sel ? 0xFFFFFFFF : 0xFF8080A0;
            if (!g_rom && modes[i] != MODE_ROM && modes[i] != MODE_OPT) col = i == g_menu_sel ? 0xFFA0A0B0 : 0xFF505068;   /* bloqueadas sin ROM */
            snprintf(line, sizeof line, "%s %s", i == g_menu_sel ? ">" : " ", items[i]);
            ui_center(84 + i * 14, line, 1, col);
        }
        ui_center(184, "1 VS 1: HOST = MANDO 1 / SE UNE = 2", 1, 0xFF80FF80);
        ui_center(197, "2 VS 2: HOST = 1 Y 2 / SE UNE = 3 Y 4", 1, 0xFF80FF80);
        ui_center(210, "EN PARTIDA: R3 = MENU", 1, 0xFF8080A0);
        ui_center(223, "O: SALIR AL XMB", 1, 0xFF8080A0);
        present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    return -1;
}

/* v1.8: submenu del modo de 4 jugadores. Devuelve MODE_HOST, MODE_JOIN o -1 (volver). Copia de la idea de ui_menu. */

static int ui_enter_code(char *out)
{
    int d[10], pos = 0, i, saved = 0;
    memset(d, 0, sizeof d);
    /* v0.2.5.1: si hay un codigo guardado de la vez anterior, aparece ya escrito; se confirma con START (no se conecta solo) */
    if (strlen(g_last_code) == 10) {
        for (i = 0; i < 10; i++) d[i] = g_last_code[i] - '0';
        saved = 1;
    }
    while (g_running) {
        uint16_t e;
        char line[40];
        pump();
        e = ui_edges();
        if (e & UI_UP)    { d[pos] = (d[pos] + 1) % 10; saved = 0; }
        if (e & UI_DOWN)  { d[pos] = (d[pos] + 9) % 10; saved = 0; }
        if (e & UI_LEFT)  { if (pos > 0) pos--; }
        if (e & (UI_RIGHT | UI_OK)) { if (pos < 9) pos++; }
        if (e & UI_CANCEL) return 0;
        if (e & UI_START) {
            for (i = 0; i < 10; i++) out[i] = (char)('0' + d[i]);
            out[10] = 0;
            {
                uint32_t vip; int vport;
                if (strcmp(g_last_code, out) != 0 && code_decode(out, &vip, &vport)) {   /* v0.2.5.1: lo recuerda para la proxima vez (aunque se apague la PS3); un codigo invalido no se guarda */
                    snprintf(g_last_code, sizeof g_last_code, "%.10s", out);
                    opts_save();
                    logf_("codigo de sala guardado en opciones.txt");
                }
            }
            return 1;
        }
if (hr_usable()) {
            hr_code_draw(d, pos, saved);
        } else {
                ui_clear();
        ui_center(20, "MEGAGENESIS V0.3.5", 2, 0xFFFFD040);
        ui_center(60, "ESCRIBE EL CODIGO DEL HOST", 1, 0xFFFFFFFF);
        for (i = 0; i < 10; i++) {
            char c[2] = { (char)('0' + d[i]), 0 };
            int x = 24 + i * 20 + (i >= 3 ? 8 : 0) + (i >= 6 ? 8 : 0);     /* grupos 3-3-4 */
            ui_text(x, 100, c, 2, i == pos ? 0xFFFFFF40 : 0xFFFFFFFF);
            if (i == pos) ui_text(x, 118, "-", 2, 0xFFFFFF40);
        }
        snprintf(line, sizeof line, "DIGITO %d DE 10", pos + 1);
        ui_center(140, line, 1, 0xFFC0C0FF);
        if (saved) ui_center(154, "ULTIMO CODIGO USADO (START: CONECTAR)", 1, 0xFF80FF80);
        ui_center(170, "ARRIBA/ABAJO: CAMBIAR   IZQ/DER: MOVER", 1, 0xFF8080A0);
        ui_center(184, "START: CONECTAR    O: CANCELAR", 1, 0xFF8080A0);
}
                present();
#ifdef NESNET_HOST
        sleep_ms(16);
#endif
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Modos                                                               */
/* ------------------------------------------------------------------ */
static void net_close(void)
{
    if (g_net >= 0) { closesocket(g_net); g_net = -1; }
    g_rxlen = 0;
}





/* v1.8: COPIAS de run_host_inner / run_host / run_client para el modo de 4. El 1vs1 de arriba no se toca. */
/* v1.8: COPIA de run_online() para el modo de 4: carga el nucleo con 4 mandos (Four Score) y corre session_loop4 */
static int run_online4(int is_host, int D)
{
    int ok;
    for (;;) {
        if (g_one) {                                  /* v0.2: 1 vs 1 = mismos 2 mandos normales que SOLO */
            if (!core_load()) { net_close(); return 0; }
        } else {
            g_four = 1;
            if (!core_load4()) { g_four = 0; net_close(); return 0; }
        }
        ok = session_loop(is_host ? 0 : 1, D, g_maxframes);
        core_unload();
        g_four = 0;
        if (!g_sw_pending) break;
        /* v0.3.9: cambio de juego: marca de fin, ROM nueva y otra sesion con el mismo delay (sin repetir el handshake) */
        g_sw_pending = 0;
        if (!game_switch_apply()) { ok = 0; break; }
    }
    net_close();
    return ok;
}

static int run_host4_inner(void)
{
    uint32_t ip = 0;
    char code[20], l2[48], l3[48];
    int lfd, D = 0, got_ip = 0, mism = 0;
    uint32_t col3;
    Upnp up;

    net_ensure();
    memset(&up, 0, sizeof up);
    if (g_cfg.upnp) {
        g_stage = "upnp";
        ui_show("CREANDO SALA...", "ABRIENDO EL PUERTO (UPNP)", NULL);
        upnp_open(g_cfg.port, &up);
        if (!g_running) return 1;
    } else {
        logf_("upnp: apagado (upnp=off en config.txt)");
    }
    g_stage = "buscando-ip";
    ui_show("CREANDO SALA...", "BUSCANDO TU IP PUBLICA", NULL);
    if (g_cfg.public_ip[0] && parse_ip(g_cfg.public_ip, &ip)) { got_ip = 1; logf_("IP publica fijada a mano (public_ip=)"); }
    else if (get_public_ip(&ip)) got_ip = 1;
    else logf_("ipify: no pude obtener la IP publica");
    if (!got_ip && up.public_ip && !ip_privada(up.public_ip)) {
        ip = up.public_ip; got_ip = 1;
        logf_("uso la IP WAN que dio el router por UPnP");
    }
    if (!got_ip) { g_err = "NO PUDE OBTENER TU IP PUBLICA"; return 0; }
    if (up.public_ip && up.public_ip != ip) {
        mism = 1;
        logf_("AVISO: la IP del router (%u.%u.%u.%u) es distinta de la que ve internet (%u.%u.%u.%u): "
              "probable CGNAT o doble NAT, desde afuera no se llega al puerto", IP4(up.public_ip), IP4(ip));
    }
    code_encode(ip, g_cfg.port, code);
    logf_("sala %s creada: ip=%u.%u.%u.%u puerto=%d codigo=%s", g_one ? "1 vs 1" : "2 vs 2", IP4(ip), g_cfg.port, code);

    lfd = tcp_listen(g_cfg.port);
    if (lfd < 0) { g_err = "NO PUDE ABRIR EL PUERTO"; return 0; }

    snprintf(l2, sizeof l2, "PUERTO TCP %d", g_cfg.port);
    col3 = 0xFFFFC040;
    if (!g_cfg.upnp)                                   snprintf(l3, sizeof l3, "UPNP APAGADO: ABRE EL PUERTO");
    else if (!up.router)                               snprintf(l3, sizeof l3, "SIN UPNP: ABRE EL PUERTO A MANO");
    else if (up.public_ip && ip_privada(up.public_ip)) snprintf(l3, sizeof l3, "ROUTER SIN IP PUBLICA (CGNAT)");
    else if (mism)                                     snprintf(l3, sizeof l3, "ROUTER E INTERNET: IP DISTINTA");
    else if (up.opened)                              { snprintf(l3, sizeof l3, "UPNP: PUERTO ABIERTO"); col3 = 0xFF80FF80; }
    else                                               snprintf(l3, sizeof l3, "UPNP RECHAZADO: ABRE EL PUERTO");
    logf_("estado en pantalla: %s", l3);
    g_stage = "esperando-amigo";
    for (;;) {
        uint16_t e;
        pump();
        if (!g_running) { closesocket(lfd); return 1; }
        e = ui_edges();
        if (e & UI_CANCEL) { closesocket(lfd); g_err = ""; return 1; }
        if (!g_one && (e & UI_TRI)) { g_adapter = (g_adapter + 1) % 3; logf_("adaptador elegido: %s", adapter_names[g_adapter]); }
if (hr_usable()) {
            hr_host_draw(code, l2, l3, col3, g_one);
        } else {
                ui_clear();
        ui_center(20, "MEGAGENESIS V0.3.5", 2, 0xFFFFD040);
        ui_center(64, g_one ? "SALA 1 VS 1 - TU CODIGO:" : "SALA 2 VS 2 - TU CODIGO:", 1, 0xFFFFFFFF);
        { char pc[24]; code_pretty(code, pc); ui_center(84, pc, 2, 0xFFFFFF40); }
        ui_center(116, "DASELO A TU AMIGO", 1, 0xFFC0C0FF);
        ui_center(136, l2, 1, 0xFFC0C0FF);
        ui_center(154, l3, 1, col3);
        ui_center(176, "ESPERANDO AL AMIGO...", 1, 0xFFFFFFFF);
        if (!g_one) { char ad[64]; snprintf(ad, sizeof ad, "ADAPTADOR (TRIANGULO): %s", adapter_names[g_adapter]); ui_center(188, ad, 1, 0xFFC0FFC0); }
        ui_center(204, "O: CANCELAR", 1, 0xFF8080A0);
}
                present();
        {
            int r = fd_wait(lfd, POLLIN, 0);
            if (r > 0) {
                struct sockaddr_in pa;
                socklen_t pl = sizeof pa;
                int c;
                memset(&pa, 0, sizeof pa);
                c = accept(lfd, (struct sockaddr *)&pa, &pl);
                if (c >= 0) {
                    uint32_t pip = ntohl(pa.sin_addr.s_addr);
                    logf_("conexion entrante de %u.%u.%u.%u", IP4(pip));
                    g_net = c; sock_nodelay(c); break;
                }
                logf_("accept fallo (errno=%d)", errno);
            }
#ifdef NESNET_HOST
            sleep_ms(16);
#endif
        }
    }
    closesocket(lfd);
    ui_show("AMIGO CONECTADO", "MIDIENDO LATENCIA...", NULL);
    if (!handshake_host4(&D)) { net_close(); return 0; }
    return run_online4(1, D);
}

static int run_host4(void)
{
    int ok = run_host4_inner();
    upnp_close();
    return ok;
}

static int run_client4(void)
{
    char code[20];
    uint32_t ip;
    int port, D = 0;

    if (g_cfg.code[0]) snprintf(code, sizeof code, "%s", g_cfg.code);
    else if (!ui_enter_code(code)) { g_err = ""; return 1; }

    if (!code_decode(code, &ip, &port)) { logf_("codigo escrito=%s: INVALIDO", code); g_err = "CODIGO INVALIDO"; return 0; }
    logf_("codigo escrito=%s -> destino %u.%u.%u.%u:%d", code, IP4(ip), port);
    net_ensure();
    g_stage = "conectando";
    {
        char l2[48];
        snprintf(l2, sizeof l2, "%u.%u.%u.%u:%d", IP4(ip), port);
        ui_show("CONECTANDO...", l2, NULL);
    }
    g_net = tcp_connect(ip, port, 10000);
    if (g_net < 0) {
        g_err = g_conn_kind == 1 ? "SIN RESPUESTA DEL HOST (10 S)" : "EL HOST RECHAZO LA CONEXION";
        return 0;
    }
    logf_("connect OK en %u ms", (unsigned)g_conn_ms);
    ui_show("CONECTADO", "SINCRONIZANDO...", NULL);
    if (!handshake_client4(&D)) { net_close(); return 0; }
    return run_online4(0, D);
}

static int run_solo(void)
{
    int again, save_adp = g_adapter;       /* g_adapter es el del online: se restaura al salir */
    do {
        again = 0;
        g_ladp = ladp_get();               /* v0.3.5: adaptador guardado para este juego (por defecto NINGUNO = 2 mandos normales, como siempre) */
        g_adapter = g_ladp;
        if (g_ladp) logf_("JUEGO LOCAL: adaptador %s", adapter_names[g_ladp]);
        if (!(g_ladp ? core_load4() : core_load())) { g_adapter = save_adp; g_ladp = 0; return 0; }
        sram_begin();                      /* v1.9: carga el guardado de bateria (si el juego lo usa) */
        g_ladp_restart = 0;
        session_loop(-1, 0, g_maxframes);
        sram_save(0);                      /* v1.9: guarda al salir (si cambio) */
        g_sram_on = 0;
        core_unload();
        again = g_ladp_restart && g_running;      /* v0.3.5: el menu R3 cambio el adaptador: se vuelve a cargar el juego */
    } while (again);
    g_adapter = save_adp; g_ladp = 0;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Programa                                                            */
/* ------------------------------------------------------------------ */
static int g_prepared;
static void app_prepare(const char *argv0)
{
    if (g_prepared) return;
    g_prepared = 1;
    if (argv0) {
        const char *s = strrchr(argv0, '/');
        if (s && s > argv0) {
            size_t n = (size_t)(s - argv0);
            if (n < sizeof g_dir) { memcpy(g_dir, argv0, n); g_dir[n] = 0; }
        }
    }
    {
        char p[300], q[300];
        snprintf(p, sizeof p, "%s/megagenesis.log", g_dir);
        snprintf(q, sizeof q, "%s/megagenesis.old.log", g_dir);
        remove(q);
        rename(p, q);                     /* conserva el log de la vez anterior */
        g_log = fopen(p, "w");
    }
    logf_("MegaGenesis v0.3.5 (Genesis Plus GX: Mega Drive, Master System y Game Gear; 1 vs 1 y 4 jugadores; JUEGO LOCAL: adaptador 4-Way / Team Player por juego en el menu R3)");
    cfg_load();
    logf_("config: res=%d render=%s zoom=%d audio=%s", g_cfg.res, g_cfg.render ? "cpu" : "gpu", g_cfg.zoom, g_cfg.audio ? "on" : "off");
    opts_load();                          /* v1.8.2: pantalla y mandos guardados en opciones.txt */
}

static int app_main(const char *argv0)
{
    int choice = -1, from_cfg;

    app_prepare(argv0);

    /* v1.7: arranca en stand-by, sin ROM. La ROM se elige en el menu (ELEGIR ROM) antes de crear/unirse/jugar */
    logf_("stand-by: sin ROM elegida (roms en %s/roms)", g_dir);

    core_boot();

    /* v1.9: si hay una ultima ROM recordada y el archivo sigue en la carpeta, queda ya elegida (el juego sigue sin arrancar) */
    if (g_last_rom[0]) {
        int i, found = -1;
        roms_scan();
        for (i = 0; i < g_nroms; i++) if (!strcmp(g_roms[i].name, g_last_rom)) found = i;
        if (found >= 0 && rom_load(found)) { logf_("ultima ROM recordada y cargada: %s", g_rom_name); g_menu_sel = 1; }
        else logf_("la ultima ROM recordada (%s) ya no esta o no se pudo leer: stand-by", g_last_rom);
    }

    from_cfg = g_cfg.mode[0] != 0;
    if (from_cfg) { logf_("config.txt trae mode=%s: se ignora, primero hay que elegir ROM en el menu", g_cfg.mode); from_cfg = 0; }
    while (g_running) {
        int ok = 1;
        if (choice < 0) choice = ui_menu();
        if (choice < 0) break;
        if (choice == MODE_ROM) {
            if (ui_rom_select(0)) g_menu_sel = 2;          /* tras elegir, el cursor pasa a CREAR SALA */
            choice = -1;
            continue;
        }
        if (choice == MODE_OPT) {                         /* v1.8.2: OPCIONES (pantalla y mandos) no necesita ROM */
            ui_options();
            choice = -1;
            continue;
        }
        if (!g_rom) { choice = -1; continue; }             /* seguridad: sin ROM no se arranca nada */
        logf_("modo elegido: %s", choice == MODE_SOLO ? "JUEGO LOCAL (adaptador por juego)" : choice == MODE_HOST1 ? "CREAR SALA 1 VS 1 (host, mando 1)" :
              choice == MODE_JOIN1 ? "UNIRSE 1 VS 1 (mando 2)" : choice == MODE_HOST ? "CREAR SALA 2 VS 2 (host, mandos 1-2)" : "UNIRSE 2 VS 2 (mandos 3-4)");
        g_err = "";
        if (choice == MODE_SOLO) ok = run_solo();
        else if (choice == MODE_HOST1 || choice == MODE_JOIN1) {      /* v0.2: 1 vs 1 (protocolo propio; el 2 vs 2 no se toca) */
            g_one = 1; g_proto = PROTO_VER2;
            ok = choice == MODE_HOST1 ? run_host4() : run_client4();
            g_one = 0; g_proto = PROTO_VER4;
        }
        else if (choice == MODE_HOST) ok = run_host4();
        else ok = run_client4();
        choice = -1;
#ifdef NESNET_HOST
        if (g_maxframes && !g_ui_has_script) g_running = 0;   /* pruebas: una sola sesion (con guion, sigue hasta que se agote) */
#endif
        if (!ok || g_err[0]) {
            logf_("fin con error: %s", g_err);
            if (g_err[0]) ui_message(g_err, "X: VOLVER AL MENU", 600);
        }
    }
    logf_("salida");
    au_close();
    retro_deinit();
    if (g_log) fclose(g_log);
    return 0;
}

#ifdef NESNET_PS3
int main(int argc, const char *argv[])
{
    app_prepare(argc > 0 ? argv[0] : NULL);
    ioPadInit(7);
    /* Modo seguro sin tocar archivos: mantener L1 al arrancar = forzar 720p; R1 = render por CPU */
    {
        int i;
        for (i = 0; i < 25; i++) {            /* ~0,5 s para que el mando responda */
            padData *d = pad_read(0);
            if (d->BTN_L1) { g_cfg.res = 720; }
            if (d->BTN_R1) { g_cfg.render = 1; }
            if (d->BTN_R2) { g_cfg.audio = 0; }
            usleep(20000);
        }
        if (g_cfg.res || g_cfg.render) logf_("config final: res=%d render=%s", g_cfg.res, g_cfg.render ? "cpu" : "gpu");
    }
    platform_init();
    au_open();
    { int rc = app_main(argc > 0 ? argv[0] : NULL); goto_launch(); return rc; }
}
#endif

#ifdef NESNET_HOST
/* Pruebas en PC:
 *   silversky_test ROM local   FRAMES            -> sin retraso, 2 jugadores simulados
 *   silversky_test ROM ref     FRAMES D          -> referencia local con retraso D
 *   silversky_test ROM host    FRAMES PUERTO [D] -> host de red
 *   silversky_test ROM client  FRAMES PUERTO     -> cliente de red (127.0.0.1)
 *   nesnet_test --ui DIR                      -> vuelca pantallas de la interfaz en PPM
 */
static void dump_ppm(const char *path)
{
    FILE *f = fopen(path, "wb");
    int i;
    if (!f) return;
    if (g_hr_on) {
        fprintf(f, "P6\n%d %d\n255\n", HR_W, HR_H);
        for (i = 0; i < HR_W * HR_H; i++) {
            uint8_t px[3] = { (uint8_t)(g_hr[i] >> 16), (uint8_t)(g_hr[i] >> 8), (uint8_t)g_hr[i] };
            fwrite(px, 1, 3, f);
        }
        fclose(f);
        return;
    }
    fprintf(f, "P6\n%d %d\n255\n", SCR_W, SCR_H);
    for (i = 0; i < SCR_W * SCR_H; i++) {
        uint8_t px[3] = { (uint8_t)(g_fb[i] >> 16), (uint8_t)(g_fb[i] >> 8), (uint8_t)g_fb[i] };
        fwrite(px, 1, 3, f);
    }
    fclose(f);
}

int main(int argc, char **argv)
{
    const char *mode;
    uint32_t frames;
    int D = 6, port = 7777, ok = 1;

    if (argc >= 3 && !strcmp(argv[1], "--hr")) {
        /* prueba v0.3.0: dibuja una pantalla de muestra y vuelca g_hr (argv[2] = carpeta) */
        static uint8_t dummy[4];
        int d9[10] = { 1, 9, 0, 2, 4, 5, 3, 1, 8, 7 }, kinds[5] = { MK_CONT, MK_SAVE, MK_LOAD, MK_RESET, MK_EXIT }, ex[STATE_SLOTS] = { 1, 0, 1, 0, 0, 0 }, i, x, y;
        const char *names[] = { "options", "code", "host", "menu4", "solo", "solo_c1", "solo_c2", "show", "solo_n", "menu_norom", "menu_rom" };
        g_rom = dummy; snprintf(g_rom_name, sizeof g_rom_name, "Mega Man X.sfc");
        for (y = 0; y < SCR_H; y++) for (x = 0; x < SCR_W; x++) g_fb_save[y * SCR_W + x] = 0xFF000000u | ((uint32_t)(40 + y / 2) << 16) | ((uint32_t)(90 + x / 3) << 8) | (uint32_t)(200 - y / 3) | (((x / 16 + y / 16) & 1) ? 0x202020u : 0);
        if (!hr_prepare()) { printf("hr_prepare fallo\n"); return 2; }
        g_screen = 1; g_volume = 80; g_netinfo = 1; g_state_slot = 2;
        for (i = 0; i < 11; i++) {
            char path[400];
            FILE *f;
            int k;
            switch (i) {
            case 0: hr_opt_draw(1); break;
            case 1: hr_code_draw(d9, 4, 0); break;
            case 2: hr_host_draw("1902453187", "PUERTO TCP 7777", "UPNP: PUERTO ABIERTO", 0xFF80FF80u, 1); break;
            case 3: hr_menu4_draw(1); break;
            case 4: hr_alt_build(); hr_solo_draw(kinds, 5, 1, -1, 0, NULL, ex); break;
            case 5: hr_alt_build(); hr_solo_draw(kinds, 5, 3, MK_RESET, 1, NULL, ex); break;
            case 6: hr_alt_build(); hr_solo_draw(kinds, 5, 2, MK_LOAD, 1, NULL, ex); break;
            case 7: hr_show_draw("CONECTANDO...", "190.245.31.87:7777", NULL); break;
            case 8: hr_alt_build(); hr_solo_draw(kinds, 3, 2, -1, 1, NULL, ex); break;
            case 9: g_rom = NULL; hr_menu_draw(3, 0, ""); g_rom = dummy; break;
            default: hr_menu_draw(1, 1, g_rom_name); break;
            }
            snprintf(path, sizeof path, "%s/hr_%s.ppm", argv[2], names[i]);
            f = fopen(path, "wb");
            if (!f) return 2;
            fprintf(f, "P6\n%d %d\n255\n", HR_W, HR_H);
            for (k = 0; k < HR_W * HR_H; k++) { uint8_t px[3] = { (uint8_t)(g_hr[k] >> 16), (uint8_t)(g_hr[k] >> 8), (uint8_t)g_hr[k] }; fwrite(px, 1, 3, f); }
            fclose(f);
        }
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "--ui")) {
        char p[300];
        static const char *items[3] = { "JUEGO LOCAL", "CREAR SALA 2 VS 2 (HOST)", "UNIRSE A SALA 2 VS 2" };
        int i;
        ui_clear();
        ui_center(20, "MEGAGENESIS V0.3.5", 2, 0xFFFFD040);
        ui_center(46, "SEGA CON NETPLAY PARA PS3", 1, 0xFFC0C0FF);
        for (i = 0; i < 3; i++) {
            char line[40];
            snprintf(line, sizeof line, "%s %s", i == 0 ? ">" : " ", items[i]);
            ui_center(90 + i * 22, line, 1, i == 0 ? 0xFFFFFFFF : 0xFF8080A0);
        }
        snprintf(p, sizeof p, "%s/menu.ppm", argv[2]); dump_ppm(p);
        {
            char code[20];
            code_encode(((uint32_t)181 << 24) | (45u << 16) | (200u << 8) | 17u, 7777, code);
            ui_clear();
            ui_center(20, "MEGAGENESIS V0.3.5", 2, 0xFFFFD040);
            ui_center(64, "TU CODIGO DE SALA:", 1, 0xFFFFFFFF);
            { char pc[24]; code_pretty(code, pc); ui_center(84, pc, 2, 0xFFFFFF40); }
            ui_center(116, "DASELO A TU AMIGO", 1, 0xFFC0C0FF);
            ui_center(136, "PUERTO 7777", 1, 0xFFC0C0FF);
            ui_center(170, "ESPERANDO AL AMIGO...", 1, 0xFFFFFFFF);
            ui_center(200, "O: CANCELAR", 1, 0xFF8080A0);
            snprintf(p, sizeof p, "%s/host.ppm", argv[2]); dump_ppm(p);
        }
        return 0;
    }

    if (argc < 4) { fprintf(stderr, "uso: %s ROM modo FRAMES [...]\n", argv[0]); return 2; }
    mode = argv[2];
    frames = (uint32_t)atoi(argv[3]);
    if (argc > 4) port = atoi(argv[4]);
    g_maxframes = frames;
    if (getenv("NESNET_UI")) { g_ui_script = getenv("NESNET_UI"); g_ui_has_script = 1; }   /* pruebas del menu de salir */
    if (getenv("NESNET_R2")) g_exit_at = (uint32_t)atoi(getenv("NESNET_R2"));
    if (getenv("NESNET_R2B")) g_exit_at2 = (uint32_t)atoi(getenv("NESNET_R2B"));
    if (getenv("NESNET_SHOTF")) {                                                /* prueba v0.3.5: cuadros con L2 */
        const char *q = getenv("NESNET_SHOTF");
        int k = 0;
        while (*q && k < 8) { g_shot_at[k++] = (uint32_t)atoi(q); while (*q && *q != ',') q++; if (*q == ',') q++; }
    }
    if (getenv("NESNET_NETINFO")) g_netinfo = atoi(getenv("NESNET_NETINFO"));   /* prueba: modo de info de red */
    if (getenv("NESNET_NOSKIP")) sk_on = 0;                                     /* prueba v0.2.5: sin salto de dibujo */
    if (getenv("NESNET_FAKEDRAW_MS")) g_fake_draw_us = (unsigned long long)atoi(getenv("NESNET_FAKEDRAW_MS")) * 1000ULL;
    if (getenv("NESNET_RESET_REF")) {                                            /* prueba v1.9.1: reinicios de la referencia "a" o "a,b" */
        const char *rr = getenv("NESNET_RESET_REF");
        g_ref_reset[0] = (uint32_t)atoi(rr);
        if (strchr(rr, ',')) g_ref_reset[1] = (uint32_t)atoi(strchr(rr, ',') + 1);
    }
    signal(SIGPIPE, SIG_IGN);
    if (!strcmp(mode, "app")) {
        /* flujo real: lee DIR/config.txt y ejecuta app_main (argv[4] = carpeta) */
        char exe[300];
        int rc;
        snprintf(exe, sizeof exe, "%s/EBOOT.BIN", argv[4]);
        if (getenv("NESNET_UI")) { g_ui_script = getenv("NESNET_UI"); g_ui_has_script = 1; }
        if (getenv("NESNET_R2")) g_exit_at = (uint32_t)atoi(getenv("NESNET_R2"));
        rc = app_main(exe);
        printf("RESULT mode=app frames=%u hash=%08X desyncs=%d rc=%d\n", (unsigned)g_frames_done,
               (unsigned)g_run_hash, g_desyncs, rc);
        return rc;
    }
    snprintf(g_cfg.rom, sizeof g_cfg.rom, "%s", argv[1]);
    g_cfg.port = port;
    if (!read_whole_file(argv[1], &g_rom, &g_romsz)) { fprintf(stderr, "no puedo leer la ROM\n"); return 2; }
    g_romcrc = crc32_buf(g_rom, g_romsz);
    g_adapter = getenv("NESNET_ADAPTER") ? atoi(getenv("NESNET_ADAPTER")) : sega_adapter_default(g_rom, g_romsz);   /* prueba */
    if (getenv("NESNET_ONE")) { g_one = 1; g_proto = PROTO_VER2; }                                                     /* prueba: 1 vs 1 */
    snprintf(g_dir, sizeof g_dir, "/tmp");
    core_boot();

    if (!strcmp(mode, "local")) {
        core_load(); session_loop(-1, 0, frames); core_unload();
    } else if (!strcmp(mode, "sticktest")) {
        /* v1.8.1: prueba de la palanca: recorre los 256 valores de cada eje y comprueba direcciones y zona muerta */
        unsigned v, bad = 0;
        for (v = 0; v < 256; v++) {
            uint16_t h = stick_nes_bits(v, 128), w = stick_nes_bits(128, v);
            int exp = v < 78 ? -1 : v > 178 ? 1 : 0;
            if (h != (exp < 0 ? NB_LEFT : exp > 0 ? NB_RIGHT : 0)) bad++;
            if (w != (exp < 0 ? NB_UP : exp > 0 ? NB_DOWN : 0)) bad++;
        }
        if (stick_nes_bits(0, 0) != (NB_LEFT | NB_UP) || stick_nes_bits(255, 255) != (NB_RIGHT | NB_DOWN) ||
            stick_nes_bits(255, 0) != (NB_RIGHT | NB_UP) || stick_nes_bits(0, 255) != (NB_LEFT | NB_DOWN) ||
            stick_nes_bits(128, 128) != 0 || stick_nes_bits(120, 140) != 0) bad++;
        printf("sticktest bad=%u (centro 128, zona muerta 78..178)\n", bad);
        return bad != 0;
    } else if (!strcmp(mode, "screentest")) {
        /* v1.8.2: pruebas del escalado de pantalla (canvas_blit_cpu, la misma funcion que usa la PS3) */
        static const int dims[4][3] = { { 1280, 720, 3 }, { 1920, 1080, 3 }, { 1920, 1080, 4 }, { 720, 480, 2 } };
        unsigned bad = 0;
        int di, md;
        static uint32_t fbuf[SCR_W * SCR_H], buf[1920 * 1080], ref[1920 * 1080];
        int x, y;
        for (y = 0; y < SCR_H; y++) for (x = 0; x < SCR_W; x++) fbuf[y * SCR_W + x] = 0xFF000000u | ((uint32_t)y << 8) | (uint32_t)x;
        for (di = 0; di < 4; di++) {
            int dw = dims[di][0], dh = dims[di][1], z = dims[di][2];
            for (md = 0; md < 3; md++) {
                int oh = SCR_H * z, ow = screen_out_w(md, dw, oh, z);
                int ox = (dw - ow) / 2, oy = (dh - oh) / 2, errs = 0, dx, dy;
                unsigned fc = 0;
                size_t i;
                for (i = 0; i < (size_t)dw * dh; i++) buf[i] = 0xDEADBEEFu;     /* basura previa: lo de fuera de la imagen debe quedar en 0 */
                canvas_blit_cpu(buf, dw, dh, md, z, fbuf, &fc);
                for (dy = 0; dy < dh; dy++)
                    for (dx = 0; dx < dw; dx++) {
                        uint32_t got = buf[(size_t)dy * dw + dx], want = 0;
                        if (dy >= oy && dy < oy + oh && dx >= ox && dx < ox + ow)
                            want = fbuf[((dy - oy) / z) * SCR_W + ((dx - ox) * SCR_W / ow)];
                        if (got != want) errs++;
                    }
                /* modo 0: identico, byte a byte, al escalado de la v1.8.1 (cada pixel repetido z veces) */
                if (md == 0) {
                    for (i = 0; i < (size_t)dw * dh; i++) ref[i] = 0;
                    for (dy = 0; dy < oh; dy++)
                        for (dx = 0; dx < SCR_W * z; dx++)
                            ref[(size_t)(oy + dy) * dw + ox + dx] = fbuf[(dy / z) * SCR_W + dx / z];
                    if (memcmp(buf, ref, (size_t)dw * dh * 4)) errs++;
                }
                /* repeticion de columnas en la primera fila: original a 720p = todas x3; 4:3 = 192 de x4 y 64 de x3; 16:9 = todas x5 */
                if (dw == 1280 && dh == 720) {
                    int run = 1, n3 = 0, n4 = 0, n5 = 0, nx = 0, row = oy * dw + ox;
                    for (dx = 1; dx <= ow; dx++) {
                        if (dx < ow && buf[row + dx] == buf[row + dx - 1]) { run++; continue; }
                        if (run == 3) n3++; else if (run == 4) n4++; else if (run == 5) n5++; else nx++;
                        run = 1;
                    }
                    if (md == 0 && !(ow == 768 && n3 == 256 && !n4 && !n5 && !nx)) errs++;
                    if (md == 1 && !(ow == 960 && n4 == 192 && n3 == 64 && !n5 && !nx)) errs++;
                    if (md == 2 && !(ow == 1280 && n5 == 256 && !n3 && !n4 && !nx)) errs++;
                }
                printf("screentest %dx%d z=%d modo=%d: imagen %dx%d en (%d,%d) errores=%d\n", dw, dh, z, md, ow, oh, ox, oy, errs);
                bad += (unsigned)errs;
            }
        }
        /* cambiar de modo no deja residuo: 16:9 durante 8 cuadros y luego original; a los 4 cuadros los bordes quedan limpios */
        {
            int dw = 1280, dh = 720, z = 3, k, dx, dy, errs = 0;
            unsigned fc = 0;
            size_t i;
            for (i = 0; i < (size_t)dw * dh; i++) buf[i] = 0;
            for (k = 0; k < 8; k++) canvas_blit_cpu(buf, dw, dh, 2, z, fbuf, &fc);
            for (k = 0; k < 4; k++) canvas_blit_cpu(buf, dw, dh, 0, z, fbuf, &fc);
            for (dy = 0; dy < dh; dy++)
                for (dx = 0; dx < dw; dx++)
                    if ((dx < 256 || dx >= 1024) && buf[(size_t)dy * dw + dx] != 0) errs++;
            printf("screentest cambio 16:9 -> original: residuos=%d\n", errs);
            bad += (unsigned)errs;
        }
        /* v0.3.7: con el fondo armado, lo de fuera de la imagen (1280x720) es el cielo del menu; en otras medidas sigue negro */
        {
            int dw = 1280, dh = 720, z = 3, dx, dy, errs = 0;
            unsigned fc = 0;
            size_t i;
            (void)hr_prepare();
            for (md = 0; md < 3; md++) {
                int oh = SCR_H * z, ow = screen_out_w(md, dw, oh, z), ox = (dw - ow) / 2, oy = (dh - oh) / 2;
                for (i = 0; i < (size_t)dw * dh; i++) buf[i] = 0xDEADBEEFu;
                fc = 0;
                canvas_blit_cpu(buf, dw, dh, md, z, fbuf, &fc);
                for (dy = 0; dy < dh; dy++)
                    for (dx = 0; dx < dw; dx++) {
                        uint32_t got = buf[(size_t)dy * dw + dx], want = g_hr_sky[(size_t)dy * HR_W + dx];
                        if (!(dy >= oy && dy < oy + oh && dx >= ox && dx < ox + ow) && got != want) errs++;
                    }
                printf("screentest fondo en barras modo=%d: listo=%d errores=%d\n", md, g_hr_ready, errs);
            }
            bad += (unsigned)errs;
            {   /* 1920x1080 sigue en negro (el fondo es de 1280x720) */
                int dw2 = 1920, dh2 = 1080, e2 = 0;
                for (i = 0; i < (size_t)dw2 * dh2; i++) buf[i] = 0xDEADBEEFu;
                fc = 0;
                canvas_blit_cpu(buf, dw2, dh2, 0, 3, fbuf, &fc);
                for (dy = 0; dy < dh2; dy++) for (dx = 0; dx < 100; dx++) if (buf[(size_t)dy * dw2 + dx] != 0) e2++;
                printf("screentest 1080p barras negras errores=%d\n", e2);
                bad += (unsigned)e2;
            }
        }
        /* costo relativo en CPU (solo orientativo, en PC) */
        {
            int dw = 1280, dh = 720, z = 3, k;
            unsigned fc = 0;
            uint32_t t0;
            for (md = 0; md < 3; md++) {
                t0 = now_ms();
                for (k = 0; k < 600; k++) canvas_blit_cpu(buf, dw, dh, md, z, fbuf, &fc);
                printf("screentest tiempo modo %d: %u ms por 600 cuadros (PC)\n", md, (unsigned)(now_ms() - t0));
            }
        }
        printf("screentest TOTAL bad=%u\n", bad);
        return bad != 0;
    } else if (!strcmp(mode, "ref4")) {
        /* v1.8: referencia de 4 jugadores locales con el mismo retraso D */
        D = argc > 4 ? atoi(argv[4]) : 6;
        g_four = 1;
        core_load4(); session_loop(-2, D, frames); core_unload();
        g_four = 0;
    } else if (!strcmp(mode, "host4")) {
        int lfd = tcp_listen(port);
        if (lfd < 0) { fprintf(stderr, "no puedo escuchar\n"); return 2; }
        if (argc > 5) g_cfg.delay = atoi(argv[5]);
        g_net = accept(lfd, NULL, NULL);
        closesocket(lfd);
        sock_nodelay(g_net);
        ok = handshake_host4(&D);
        if (ok) ok = run_online4(1, D);
        if (!ok) fprintf(stderr, "ERROR: %s\n", g_err);
    } else if (!strcmp(mode, "client4")) {
        int tries;
        for (tries = 0; tries < 50 && g_net < 0; tries++) {
            g_net = tcp_connect(0x7F000001u, port, 2000);
            if (g_net < 0) sleep_ms(100);
        }
        if (g_net < 0) { fprintf(stderr, "no pude conectar\n"); return 2; }
        ok = handshake_client4(&D);
        if (ok) ok = run_online4(0, D);
        if (!ok) fprintf(stderr, "ERROR: %s\n", g_err);
    } else if (!strcmp(mode, "codetest")) {
        /* v1.9.1: codigo de 10 digitos (solo la IP); el puerto sale de config.txt */
        char c[20], pc[24]; uint32_t ip; int p, n = 0, bad = 0;
        uint32_t t;
        g_cfg.port = 7777;
        for (t = 0; t < 200000; t++) {
            uint32_t a = t * 2654435761u;
            code_encode(a ? a : 1, 7777, c);
            if (strlen(c) != 10 || !code_decode(c, &ip, &p) || ip != (a ? a : 1) || p != 7777) bad++;
            code_pretty(c, pc);
            if (strlen(pc) != 12 || !code_decode(pc, &ip, &p) || ip != (a ? a : 1)) bad++;      /* con espacios tambien */
            n++;
        }
        code_encode(0xB92DC811u, 7777, c);                                  /* 185.45.200.17 */
        if (strcmp(c, "3106785297")) { bad++; printf("codetest muestra: %s\n", c); }
        code_encode(0x01020304u, 7777, c);
        if (strcmp(c, "0016909060")) { bad++; printf("codetest muestra2: %s\n", c); }
        if (code_decode("12345", &ip, &p) || code_decode("12345678901", &ip, &p) || code_decode("4294967296", &ip, &p) ||
            code_decode("0000000000", &ip, &p) || code_decode("123456789012345", &ip, &p)) { bad++; printf("codetest: acepto un codigo malo\n"); }
        printf("codetest n=%d bad=%d\n", n, bad);
        return bad != 0;
    } else if (!strcmp(mode, "statetest")) {
        /* v1.9.1: guardar y cargar estado. Tras cargar, los siguientes cuadros deben dar exactamente los mismos CRC de video. */
        static uint32_t ca[300], cb[300], cc[300];
        uint32_t f;
        size_t n;
        uint8_t *buf;
        unsigned bad = 0;
        core_load();
        n = retro_serialize_size();
        printf("statetest: el nucleo pide %u bytes de estado\n", (unsigned)n);
        for (f = 0; f < 300; f++) step_frame(script_input(0, f), script_input(1, f));
        buf = (uint8_t *)malloc(n);
        if (!buf || !retro_serialize(buf, n)) { printf("statetest: no pude serializar\n"); return 1; }
        for (f = 300; f < 600; f++) { step_frame(script_input(0, f), script_input(1, f)); ca[f - 300] = g_frame_crc; }
        if (!retro_unserialize(buf, n)) { printf("statetest: no pude cargar\n"); return 1; }
        for (f = 300; f < 600; f++) { step_frame(script_input(0, f), script_input(1, f)); cb[f - 300] = g_frame_crc; }
        for (f = 0; f < 300; f++) if (ca[f] != cb[f]) bad++;
        printf("statetest memoria: cuadros distintos tras cargar = %u\n", bad);
        /* por archivo: guardar en la ranura 2, seguir, cargar, repetir */
        retro_unserialize(buf, n);
        free(buf);
        mkdir("/tmp/nn_state_test", 0777);
        snprintf(g_dir, sizeof g_dir, "/tmp/nn_state_test");
        if (!state_save(1)) { printf("statetest: no pude guardar archivo\n"); return 1; }
        for (f = 300; f < 600; f++) { step_frame(script_input(0, f), script_input(1, f)); ca[f - 300] = g_frame_crc; }
        if (state_load(1) != 1) { printf("statetest: no pude cargar archivo\n"); return 1; }
        for (f = 300; f < 600; f++) { step_frame(script_input(0, f), script_input(1, f)); cc[f - 300] = g_frame_crc; }
        {
            unsigned bad2 = 0;
            for (f = 0; f < 300; f++) if (ca[f] != cc[f]) bad2++;
            printf("statetest archivo: cuadros distintos tras cargar = %u\n", bad2);
            bad += bad2;
        }
        printf("statetest existe(ranura 2)=%d existe(ranura 1)=%d\n", state_exists(1), state_exists(0));
        core_unload();
        return bad != 0;
    }
    printf("RESULT mode=%s frames=%u hash=%08X desyncs=%d D=%d first_desync=%d\n", mode,
           (unsigned)g_frames_done, (unsigned)g_run_hash, g_desyncs, D,
           g_first_desync == NO_FRAME ? -1 : (int)g_first_desync);
    return ok ? 0 : 1;
}
#endif
