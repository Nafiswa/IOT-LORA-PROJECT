/*
 * LoRa Chat Minimal avec Relais Mesh
 * Version simplifiée avec gestion des salons et relay intelligent  
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

#include "thread.h"
#include "shell.h"
#include "net/netdev.h"
#include "net/netdev/lora.h"
#include "net/lora.h"
#include "board.h"
#include "sx127x_internal.h"
#include "sx127x_params.h"
#include "sx127x_netdev.h"
#include "fmt.h"
#include "xtimer.h"

/* ==================== CONFIGURATION ==================== */
#define SX127X_LORA_MSG_QUEUE   (16U)
#define SX127X_STACKSIZE        (THREAD_STACKSIZE_DEFAULT)
#define MSG_TYPE_ISR            (0x3456)

#define MY_NODE_NAME "NODE1"    // ⚠️ CHANGEZ pour chaque nœud (NODE2, NODE3, etc.)
#define MAX_SALONS 3            // Maximum 3 salons
#define MAX_NODES 10            // Maximum 10 nœuds mémorisés
#define MAX_HISTORY 5           // Historique de 5 messages
#define DEFAULT_TTL 5           // TTL par défaut (nombre de sauts)

/* Relay mesh configuration */
#define RELAY_QUEUE_MAX 8       // Queue de relais max
#define SNR_THRESHOLD 5         // Seuil SNR par défaut (dB)

/* ==================== STRUCTURES ==================== */

/* Structure salon */
typedef struct {
    char name[20];
    uint8_t active;
} salon_t;

/* Structure nœud */
typedef struct {
    char name[16];
    uint16_t last_msg_id;
    uint8_t active;
} node_t;

/* Structure historique */
typedef struct {
    char from[16];
    char to[20];
    char type;
    char msg[64];
    uint8_t ttl;
    int8_t snr;
} history_t;

/* Structure relay queue */
typedef struct {
    char raw_msg[256];
    uint32_t relay_delay_ms;
    uint32_t queued_at_ms;
    uint8_t ttl;
} relay_msg_t;

/* ==================== VARIABLES GLOBALES ==================== */
static char stack[SX127X_STACKSIZE];
static kernel_pid_t _recv_pid;
static char message[256];
static sx127x_t sx127x;

static salon_t my_salons[MAX_SALONS] = {0};
static node_t known_nodes[MAX_NODES] = {0};
static history_t msg_history[MAX_HISTORY] = {0};
static uint8_t history_index = 0;

/* Relay mesh */
static char relay_stack[THREAD_STACKSIZE_DEFAULT + 512];
static relay_msg_t relay_queue[RELAY_QUEUE_MAX];
static uint8_t relay_queue_count = 0;
static int8_t snr_threshold = SNR_THRESHOLD;

/* Message counter */
static uint16_t current_msg_id = 1;

/* ==================== FONCTIONS UTILITAIRES ==================== */

/* Vérifier si dans un salon */
static int am_i_in_salon(const char *salon_name) {
    for (int i = 0; i < MAX_SALONS; i++) {
        if (my_salons[i].active && strcmp(my_salons[i].name, salon_name) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Mémoriser/mettre à jour un nœud */
static void remember_node(const char *node_name, uint16_t msg_id) {
    /* Vérifier s'il existe déjà */
    for (int i = 0; i < MAX_NODES; i++) {
        if (known_nodes[i].active && strcmp(known_nodes[i].name, node_name) == 0) {
            known_nodes[i].last_msg_id = msg_id;
            return;
        }
    }
    
    /* Nouveau nœud - trouver un slot libre */
    for (int i = 0; i < MAX_NODES; i++) {
        if (!known_nodes[i].active) {
            strncpy(known_nodes[i].name, node_name, 15);
            known_nodes[i].name[15] = '\0';
            known_nodes[i].last_msg_id = msg_id;
            known_nodes[i].active = 1;
            printf("[NEW] Nœud découvert : %s\n", node_name);
            return;
        }
    }
}

/* Ajouter à l'historique */
static void add_to_history(const char *from, char type, const char *to, 
                          const char *msg, uint8_t ttl, int8_t snr) {
    strncpy(msg_history[history_index].from, from, 15);
    msg_history[history_index].type = type;
    strncpy(msg_history[history_index].to, to, 19);
    strncpy(msg_history[history_index].msg, msg, 63);
    msg_history[history_index].ttl = ttl;
    msg_history[history_index].snr = snr;
    
    msg_history[history_index].from[15] = '\0';
    msg_history[history_index].to[19] = '\0';
    msg_history[history_index].msg[63] = '\0';
    
    history_index = (history_index + 1) % MAX_HISTORY;
}

/* Vérifier si message déjà vu (éviter les boucles) */
static int already_seen(const char *node_name, uint16_t msg_id) {
    for (int i = 0; i < MAX_NODES; i++) {
        if (known_nodes[i].active && 
            strcmp(known_nodes[i].name, node_name) == 0 &&
            known_nodes[i].last_msg_id == msg_id) {
            return 1;  /* Déjà vu */
        }
    }
    return 0;
}

/* ==================== RELAIS MESH ==================== */

/* Calculer délai de relais basé sur SNR */
static uint32_t calculate_relay_delay(int8_t snr) {
    uint32_t base_delay = 100;  /* 100ms de base */
    uint32_t snr_delay;
    
    /* Bon signal = attendre plus (basse priorité) */
    if (snr >= 10) {
        snr_delay = 300;
    } else if (snr >= 5) {
        snr_delay = 200;
    } else if (snr >= 0) {
        snr_delay = 100;
    } else if (snr >= -10) {
        snr_delay = 50;
    } else {
        snr_delay = 20;  /* Mauvais signal = haute priorité */
    }
    
    /* Ajouter un peu de random pour éviter collisions */
    snr_delay += (rand() % 50);
    
    return base_delay + snr_delay;
}

/* Ajouter message à la queue de relais */
static int queue_for_relay(const char *raw_msg, uint8_t ttl, int8_t snr) {
    /* Ne pas relayer si TTL épuisé */
    if (ttl == 0) {
        return 0;
    }
    
    /* Vérifier seuil SNR */
    if (snr > snr_threshold) {
        printf("[RELAY] SNR %d > seuil %d, pas de relais\n", snr, snr_threshold);
        return 0;
    }
    
    /* Vérifier si queue pleine */
    if (relay_queue_count >= RELAY_QUEUE_MAX) {
        printf("[RELAY] Queue pleine, message ignoré\n");
        return -1;
    }
    
    /* Ajouter à la queue */
    relay_msg_t *msg = &relay_queue[relay_queue_count];
    strncpy(msg->raw_msg, raw_msg, sizeof(msg->raw_msg) - 1);
    msg->raw_msg[sizeof(msg->raw_msg) - 1] = '\0';
    msg->relay_delay_ms = calculate_relay_delay(snr);
    msg->ttl = ttl - 1;  /* Décrémenter TTL */
    msg->queued_at_ms = xtimer_now_usec() / 1000;
    
    relay_queue_count++;
    
    printf("[RELAY] Queued : délai=%lu ms, nouveau TTL=%u\n", 
           msg->relay_delay_ms, msg->ttl);
    
    return 1;
}

/* Thread de relais - traite la queue */
void *_relay_thread(void *arg) {
    (void)arg;
    
    while (1) {
        xtimer_usleep(50 * 1000);  /* Check toutes les 50ms */
        
        if (relay_queue_count == 0) {
            continue;
        }
        
        uint32_t now_ms = xtimer_now_usec() / 1000;
        int i = 0;
        
        while (i < relay_queue_count) {
            relay_msg_t *msg = &relay_queue[i];
            uint32_t elapsed = now_ms - msg->queued_at_ms;
            
            /* Vérifier si délai expiré */
            if (elapsed >= msg->relay_delay_ms) {
                printf("[RELAY] Relais après %lu ms (TTL->%u)\n", elapsed, msg->ttl);
                
                /* Reconstruire message avec nouveau TTL */
                static char modified_msg[256];
                static char msg_copy[256];
                strncpy(msg_copy, msg->raw_msg, sizeof(msg_copy) - 1);
                msg_copy[sizeof(msg_copy) - 1] = '\0';
                
                /* Parser : <emetteur>:<type>:<cible>:<msg_id>:<old_ttl>:<message> */
                char *emetteur = msg_copy;
                char *p1 = strchr(msg_copy, ':');
                if (p1) {
                    *p1 = '\0';
                    char *type_str = p1 + 1;
                    char type = *type_str;
                    
                    char *p2 = strchr(type_str, ':');
                    if (p2) {
                        *p2 = '\0';
                        char *cible = p2 + 1;
                        
                        char *p3 = strchr(cible, ':');
                        if (p3) {
                            *p3 = '\0';
                            char *msg_id_str = p3 + 1;
                            
                            char *p4 = strchr(msg_id_str, ':');
                            if (p4) {
                                *p4 = '\0';
                                uint16_t msg_id = (uint16_t)atoi(msg_id_str);
                                
                                char *p5 = strchr(p4 + 1, ':');
                                if (p5) {
                                    char *message = p5 + 1;
                                    
                                    /* Reconstruire avec nouveau TTL */
                                    snprintf(modified_msg, sizeof(modified_msg), "%s:%c:%s:%u:%u:%s",
                                            emetteur, type, cible, msg_id, msg->ttl, message);
                                    
                                    /* Envoyer */
                                    iolist_t iolist = {
                                        .iol_base = modified_msg,
                                        .iol_len = strlen(modified_msg) + 1
                                    };
                                    
                                    netdev_t *netdev = &sx127x.netdev;
                                    if (netdev->driver->send(netdev, &iolist) != -ENOTSUP) {
                                        printf("[RELAY] ✓ Message relayé : %s\n", modified_msg);
                                    } else {
                                        printf("[RELAY] Erreur envoi (radio occupée)\n");
                                    }
                                }
                            }
                        }
                    }
                }
                
                /* Retirer de la queue */
                for (int j = i; j < relay_queue_count - 1; j++) {
                    relay_queue[j] = relay_queue[j + 1];
                }
                relay_queue_count--;
                /* Ne pas incrémenter i */
            } else {
                i++;
            }
        }
    }
    
    return NULL;
}

/* ==================== TRAITEMENT MESSAGES ==================== */

/*
 * Format message : <emetteur>:<type>:<cible>:<msg_id>:<ttl>:<message>
 * Types : B=Broadcast, D=Direct, S=Salon
 * Exemple : NODE1:S:general:42:5:Bonjour le salon
 */
static void process_received_message(char *raw_msg, int8_t snr) {
    static char buf[256];
    strncpy(buf, raw_msg, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    
    /* Parser : emetteur */
    char *emetteur = buf;
    char *p1 = strchr(buf, ':');
    if (!p1) return;
    *p1 = '\0';
    
    /* Ignorer mes propres messages */
    if (strcmp(emetteur, MY_NODE_NAME) == 0) {
        return;
    }
    
    /* Parser : type */
    char *type_str = p1 + 1;
    if (!*type_str) return;
    char type = *type_str;
    char *p2 = strchr(type_str, ':');
    if (!p2) return;
    *p2 = '\0';
    
    /* Parser : cible */
    char *cible = p2 + 1;
    char *p3 = strchr(cible, ':');
    if (!p3) return;
    *p3 = '\0';
    
    /* Parser : msg_id */
    char *msg_id_str = p3 + 1;
    char *p4 = strchr(msg_id_str, ':');
    if (!p4) return;
    *p4 = '\0';
    uint16_t msg_id = (uint16_t)atoi(msg_id_str);
    
    /* Parser : TTL */
    char *ttl_str = p4 + 1;
    char *p5 = strchr(ttl_str, ':');
    if (!p5) return;
    *p5 = '\0';
    uint8_t ttl = (uint8_t)atoi(ttl_str);
    
    /* Message */
    char *msg = p5 + 1;
    
    /* Vérifier si déjà vu (éviter boucles) */
    if (already_seen(emetteur, msg_id)) {
        return;  /* Déjà traité */
    }
    
    /* Filtrer : est-ce pour moi ? */
    int for_me = 0;
    
    if (type == 'B') {
        for_me = 1;
    } else if (type == 'D') {
        if (strcmp(cible, MY_NODE_NAME) == 0) {
            for_me = 1;
        }
    } else if (type == 'S') {
        if (am_i_in_salon(cible)) {
            for_me = 1;
        }
    }
    
    if (!for_me) {
        /* Pas pour moi, mais peut-être à relayer */
        queue_for_relay(raw_msg, ttl, snr);
        return;
    }
    
    /* Mémoriser */
    remember_node(emetteur, msg_id);
    add_to_history(emetteur, type, cible, msg, ttl, snr);
    
    /* Afficher */
    printf("\n>> ");
    if (type == 'B') {
        printf("[BROADCAST] %s : %s\n", emetteur, msg);
    } else if (type == 'D') {
        printf("[DIRECT] %s -> moi : %s\n", emetteur, msg);
    } else if (type == 'S') {
        printf("[SALON #%s] %s : %s\n", cible, emetteur, msg);
    }
    printf("   [SNR: %d dB | TTL: %u | ID: %u]\n", snr, ttl, msg_id);
    
    /* Ajouter à la queue relay */
    queue_for_relay(raw_msg, ttl, snr);
}

/* ==================== COMMANDES SHELL ==================== */

/* Commande : rejoindre salon */
int join_cmd(int argc, char **argv) {
    if (argc < 2) {
        puts("Usage: join <nom_salon>");
        return -1;
    }
    
    char *salon = argv[1];
    if (strlen(salon) == 0 || strlen(salon) > 19) {
        puts("Nom invalide (1-19 caractères)");
        return -1;
    }
    
    if (am_i_in_salon(salon)) {
        printf("Déjà dans le salon '%s'\n", salon);
        return 0;
    }
    
    for (int i = 0; i < MAX_SALONS; i++) {
        if (!my_salons[i].active) {
            strncpy(my_salons[i].name, salon, 19);
            my_salons[i].name[19] = '\0';
            my_salons[i].active = 1;
            printf("✓ Rejoint : #%s\n", salon);
            return 0;
        }
    }
    
    printf("Max %d salons atteint\n", MAX_SALONS);
    return -1;
}

/* Commande : quitter salon */
int leave_cmd(int argc, char **argv) {
    if (argc < 2) {
        puts("Usage: leave <nom_salon>");
        return -1;
    }
    
    char *salon = argv[1];
    
    for (int i = 0; i < MAX_SALONS; i++) {
        if (my_salons[i].active && strcmp(my_salons[i].name, salon) == 0) {
            my_salons[i].active = 0;
            printf("✓ Quitté : #%s\n", salon);
            return 0;
        }
    }
    
    printf("Pas dans le salon '%s'\n", salon);
    return -1;
}

/* Commande : lister salons */
int salons_cmd(int argc, char **argv) {
    (void)argc;
    (void)argv;
    
    puts("Mes salons :");
    int count = 0;
    
    for (int i = 0; i < MAX_SALONS; i++) {
        if (my_salons[i].active) {
            printf("  - #%s\n", my_salons[i].name);
            count++;
        }
    }
    
    if (count == 0) {
        puts("  (aucun)");
    }
    
    printf("Total : %d/%d\n", count, MAX_SALONS);
    return 0;
}

/* Commande : envoyer message */
int send_msg_cmd(int argc, char **argv) {
    if (argc < 3) {
        puts("Usage:");
        puts("  msg b <texte>              - Broadcast");
        puts("  msg d <node> <texte>       - Direct");
        puts("  msg s <salon> <texte>      - Salon");
        puts("  msg b <texte> ttl=3        - Avec TTL custom");
        return -1;
    }
    
    static char frame[256];
    char type;
    char cible[20] = "";
    char texte[64] = "";
    uint8_t ttl = DEFAULT_TTL;
    
    /* Parser selon type */
    if (strcmp(argv[1], "b") == 0) {
        type = 'B';
        int start = 2;
        for (int i = start; i < argc; i++) {
            if (strncmp(argv[i], "ttl=", 4) == 0) {
                ttl = (uint8_t)atoi(argv[i] + 4);
            } else {
                if (texte[0]) strncat(texte, " ", 63 - strlen(texte));
                strncat(texte, argv[i], 63 - strlen(texte));
            }
        }
    } else if (strcmp(argv[1], "d") == 0) {
        if (argc < 4) {
            puts("Usage: msg d <node> <texte>");
            return -1;
        }
        type = 'D';
        strncpy(cible, argv[2], 19);
        cible[19] = '\0';
        for (int i = 3; i < argc; i++) {
            if (strncmp(argv[i], "ttl=", 4) == 0) {
                ttl = (uint8_t)atoi(argv[i] + 4);
            } else {
                if (texte[0]) strncat(texte, " ", 63 - strlen(texte));
                strncat(texte, argv[i], 63 - strlen(texte));
            }
        }
    } else if (strcmp(argv[1], "s") == 0) {
        if (argc < 4) {
            puts("Usage: msg s <salon> <texte>");
            return -1;
        }
        type = 'S';
        strncpy(cible, argv[2], 19);
        cible[19] = '\0';
        
        if (!am_i_in_salon(cible)) {
            printf("Pas dans le salon '%s'\n", cible);
            printf("Utilisez 'join %s' d'abord\n", cible);
            return -1;
        }
        
        for (int i = 3; i < argc; i++) {
            if (strncmp(argv[i], "ttl=", 4) == 0) {
                ttl = (uint8_t)atoi(argv[i] + 4);
            } else {
                if (texte[0]) strncat(texte, " ", 63 - strlen(texte));
                strncat(texte, argv[i], 63 - strlen(texte));
            }
        }
    } else {
        puts("Type invalide : b, d, ou s");
        return -1;
    }
    
    /* Construire frame : <emetteur>:<type>:<cible>:<msg_id>:<ttl>:<message> */
    snprintf(frame, sizeof(frame), "%s:%c:%s:%u:%u:%s", 
             MY_NODE_NAME, type, cible, current_msg_id, ttl, texte);
    current_msg_id++;
    
    /* Envoyer */
    iolist_t iolist = {
        .iol_base = frame,
        .iol_len = strlen(frame) + 1
    };
    
    netdev_t *netdev = &sx127x.netdev;
    if (netdev->driver->send(netdev, &iolist) == -ENOTSUP) {
        puts("Erreur: radio occupée");
        return -1;
    }
    
    printf("✓ Envoyé (TTL=%u, ID=%u)\n", ttl, current_msg_id - 1);
    return 0;
}

/* Commande : lister nœuds */
int nodes_cmd(int argc, char **argv) {
    (void)argc;
    (void)argv;
    
    puts("Nœuds connus :");
    int count = 0;
    
    for (int i = 0; i < MAX_NODES; i++) {
        if (known_nodes[i].active) {
            printf("  - %s (dernier msg: %u)\n", 
                   known_nodes[i].name, known_nodes[i].last_msg_id);
            count++;
        }
    }
    
    if (count == 0) {
        puts("  (aucun)");
    }
    
    return 0;
}

/* Commande : historique */
int hist_cmd(int argc, char **argv) {
    (void)argc;
    (void)argv;
    
    puts("Historique :");
    
    int start = history_index;
    for (int i = 0; i < MAX_HISTORY; i++) {
        int idx = (start + i) % MAX_HISTORY;
        if (msg_history[idx].from[0] != '\0') {
            const char *type_str;
            if (msg_history[idx].type == 'B') type_str = "BROADCAST";
            else if (msg_history[idx].type == 'D') type_str = "DIRECT";
            else if (msg_history[idx].type == 'S') type_str = "SALON";
            else type_str = "?";
            
            printf("[%d] [%s] %s->%s : %s\n", 
                   i + 1, type_str, msg_history[idx].from, 
                   msg_history[idx].to, msg_history[idx].msg);
            printf("    TTL=%u SNR=%d dB\n", 
                   msg_history[idx].ttl, msg_history[idx].snr);
        }
    }
    
    return 0;
}

/* Commande : config seuil SNR */
int snr_cmd(int argc, char **argv) {
    if (argc < 2) {
        printf("Seuil SNR actuel : %d dB\n", snr_threshold);
        puts("Messages avec SNR > seuil ne sont PAS relayés");
        puts("Usage: snr <valeur>");
        return 0;
    }
    
    snr_threshold = (int8_t)atoi(argv[1]);
    printf("✓ Seuil SNR = %d dB\n", snr_threshold);
    return 0;
}

/* Commande : état relay queue */
int relayq_cmd(int argc, char **argv) {
    (void)argc;
    (void)argv;
    
    printf("\n=== RELAY QUEUE ===\n");
    printf("Taille : %u/%u messages\n", relay_queue_count, RELAY_QUEUE_MAX);
    printf("Seuil SNR : %d dB\n", snr_threshold);
    
    if (relay_queue_count == 0) {
        puts("Queue vide");
        return 0;
    }
    
    uint32_t now = xtimer_now_usec() / 1000;
    
    for (uint8_t i = 0; i < relay_queue_count; i++) {
        relay_msg_t *msg = &relay_queue[i];
        uint32_t elapsed = now - msg->queued_at_ms;
        uint32_t remaining = (elapsed < msg->relay_delay_ms) ? 
                             (msg->relay_delay_ms - elapsed) : 0;
        
        printf("[%u] TTL->%u | Délai total: %lu ms | Restant: %lu ms\n",
               i + 1, msg->ttl, msg->relay_delay_ms, remaining);
    }
    
    return 0;
}

/* ==================== COMMANDES DE BASE ==================== */

int lora_setup_cmd(int argc, char **argv) {
    if (argc < 4) {
        puts("Usage: setup <bw> <sf> <cr>");
        puts("  ex: setup 125 7 5");
        return -1;
    }
    
    int bw = atoi(argv[1]);
    uint8_t lora_bw;
    
    switch (bw) {
        case 125: lora_bw = LORA_BW_125_KHZ; break;
        case 250: lora_bw = LORA_BW_250_KHZ; break;
        case 500: lora_bw = LORA_BW_500_KHZ; break;
        default:
            puts("BW invalide (125, 250, 500)");
            return -1;
    }
    
    uint8_t lora_sf = atoi(argv[2]);
    if (lora_sf < 7 || lora_sf > 12) {
        puts("SF invalide (7-12)");
        return -1;
    }
    
    int cr = atoi(argv[3]);
    if (cr < 5 || cr > 8) {
        puts("CR invalide (5-8)");
        return -1;
    }
    uint8_t lora_cr = (uint8_t)(cr - 4);
    
    netdev_t *netdev = &sx127x.netdev;
    netdev->driver->set(netdev, NETOPT_BANDWIDTH, &lora_bw, sizeof(lora_bw));
    netdev->driver->set(netdev, NETOPT_SPREADING_FACTOR, &lora_sf, sizeof(lora_sf));
    netdev->driver->set(netdev, NETOPT_CODING_RATE, &lora_cr, sizeof(lora_cr));
    
    puts("✓ Config LoRa appliquée");
    return 0;
}

int channel_cmd(int argc, char **argv) {
    if (argc < 3 || strcmp(argv[1], "set") != 0) {
        puts("Usage: channel set <freq_hz>");
        puts("  ex: channel set 868100000");
        return -1;
    }
    
    uint32_t chan = atoi(argv[2]);
    netdev_t *netdev = &sx127x.netdev;
    netdev->driver->set(netdev, NETOPT_CHANNEL_FREQUENCY, &chan, sizeof(chan));
    printf("✓ Fréquence : %lu Hz\n", chan);
    return 0;
}

int listen_cmd(int argc, char **argv) {
    (void)argc;
    (void)argv;
    
    netdev_t *netdev = &sx127x.netdev;
    const netopt_enable_t single = false;
    netdev->driver->set(netdev, NETOPT_SINGLE_RECEIVE, &single, sizeof(single));
    
    const uint32_t timeout = 0;
    netdev->driver->set(netdev, NETOPT_RX_TIMEOUT, &timeout, sizeof(timeout));
    
    netopt_state_t state = NETOPT_STATE_RX;
    netdev->driver->set(netdev, NETOPT_STATE, &state, sizeof(state));
    
    puts("✓ Mode écoute");
    return 0;
}

/* ==================== CALLBACK EVENTS ==================== */

static void _event_cb(netdev_t *dev, netdev_event_t event) {
    if (event == NETDEV_EVENT_ISR) {
        msg_t msg;
        msg.type = MSG_TYPE_ISR;
        msg.content.ptr = dev;
        if (msg_send(&msg, _recv_pid) <= 0) {
            puts("WARN: interrupt perdue");
        }
    } else {
        switch (event) {
            case NETDEV_EVENT_RX_COMPLETE: {
                netdev_lora_rx_info_t packet_info;
                size_t len = dev->driver->recv(dev, NULL, 0, 0);
                dev->driver->recv(dev, message, len, &packet_info);
                message[len] = '\0';
                process_received_message(message, (int8_t)packet_info.snr);
                break;
            }
            case NETDEV_EVENT_TX_COMPLETE:
                puts("✓ TX terminé, retour écoute");
                netopt_state_t state = NETOPT_STATE_RX;
                dev->driver->set(dev, NETOPT_STATE, &state, sizeof(state));
                break;
            default:
                break;
        }
    }
}

void *_recv_thread(void *arg) {
    (void)arg;
    static msg_t _msg_q[SX127X_LORA_MSG_QUEUE];
    msg_init_queue(_msg_q, SX127X_LORA_MSG_QUEUE);
    
    while (1) {
        msg_t msg;
        msg_receive(&msg);
        if (msg.type == MSG_TYPE_ISR) {
            netdev_t *dev = msg.content.ptr;
            dev->driver->isr(dev);
        }
    }
    return NULL;
}

int init_sx1272_cmd(int argc, char **argv) {
    (void)argc;
    (void)argv;
    
    sx127x.params = sx127x_params[0];
    netdev_t *netdev = &sx127x.netdev;
    netdev->driver = &sx127x_driver;
    netdev->event_callback = _event_cb;
    
    if (netdev->driver->init(netdev) < 0) {
        puts("ERREUR: Init SX127x");
        return 1;
    }
    
    _recv_pid = thread_create(stack, sizeof(stack), THREAD_PRIORITY_MAIN - 1,
                              THREAD_CREATE_STACKTEST, _recv_thread, NULL,
                              "recv_thread");
    
    if (_recv_pid <= KERNEL_PID_UNDEF) {
        puts("ERREUR: Thread recv");
        return 1;
    }
    
    /* Créer thread relay */
    kernel_pid_t relay_pid = thread_create(relay_stack, sizeof(relay_stack),
                              THREAD_PRIORITY_MAIN - 2,
                              THREAD_CREATE_STACKTEST, _relay_thread, NULL,
                              "relay_thread");
    
    if (relay_pid <= KERNEL_PID_UNDEF) {
        puts("ERREUR: Thread relay");
        return 1;
    }
    
    puts("✓ SX127x + Relay initialisés");
    return 0;
}

/* ==================== TABLE COMMANDES ==================== */

static const shell_command_t shell_commands[] = {
    { "init",    "Init radio",           init_sx1272_cmd },
    { "setup",   "Config LoRa",          lora_setup_cmd },
    { "channel", "Set fréquence",        channel_cmd },
    { "listen",  "Mode écoute",          listen_cmd },
    { "msg",     "Envoyer message",      send_msg_cmd },
    { "join",    "Rejoindre salon",      join_cmd },
    { "leave",   "Quitter salon",        leave_cmd },
    { "salons",  "Lister salons",        salons_cmd },
    { "nodes",   "Nœuds connus",         nodes_cmd },
    { "hist",    "Historique",           hist_cmd },
    { "snr",     "Seuil SNR relay",      snr_cmd },
    { "relayq",  "État queue relay",     relayq_cmd },
    { NULL, NULL, NULL }
};

/* ==================== MAIN ==================== */

int main(void) {
    printf("\n╔═══════════════════════════════════════╗\n");
    printf("║  LoRa Chat Mesh - Node: %-12s ║\n", MY_NODE_NAME);
    printf("╚═══════════════════════════════════════╝\n\n");
    
    puts("📡 COMMANDES DISPONIBLES:");
    puts("  init              - Initialiser radio");
    puts("  setup 125 7 5     - Config LoRa");
    puts("  channel set 868100000");
    puts("  listen            - Mode écoute");
    puts("\n💬 MESSAGERIE:");
    puts("  msg b <texte>                - Broadcast");
    puts("  msg d <node> <texte>         - Direct");
    puts("  msg s <salon> <texte>        - Salon");
    puts("  msg b <texte> ttl=3          - Avec TTL");
    puts("\n🏠 SALONS:");
    puts("  join <salon>      - Rejoindre");
    puts("  leave <salon>     - Quitter");
    puts("  salons            - Lister");
    puts("\n🔁 MESH RELAY:");
    puts("  snr <val>         - Seuil SNR");
    puts("  relayq            - État queue");
    puts("  nodes             - Nœuds vus");
    puts("  hist              - Historique\n");
    
    char line_buf[SHELL_DEFAULT_BUFSIZE];
    shell_run(shell_commands, line_buf, SHELL_DEFAULT_BUFSIZE);
    
    return 0;
}
