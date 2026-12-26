# Technic Direct — assistance à distance par ID unique (hors réseau local)

Technic Direct permet à un technicien Technic Informatique de prendre la main
sur l'ordinateur d'un client **sans être sur le même réseau local et sans VPN**
(Tailscale ou autre), grâce à un **ID unique** affiché sur la machine du client.

```
┌───────────────┐          1. REG <ID> (sortant, TCP/TLS)          ┌──────────────┐
│  PC CLIENT    │◄───────────────────────────────────────────────  │              │
│  Technic      │   aucune configuration de routeur nécessaire    │   RELAIS     │
│  Remote Host  │                                                  │  Technic     │
│  (port 7444)  │◄──────── 3. tunnel HTTP par requête ────────────►│  Direct      │
└──────▲────────┘                                                  │              │
       │ 2. tunnel local                                           │  port 8446   │
       │    (connector.mjs → 127.0.0.1:7444)                       │  port 8447   │
       │                                                    4. /r/<ID>/... │
┌──────┴──────────────────────────────────────────────────────────┐──────────────┘
│  TECHNICIEN : navigateur → https://relais.example.com/          │
│  saisit l'ID à 10 chiffres → la session s'ouvre                    │
└─────────────────────────────────────────────────────────────────┘
```

- **Signalisation + interface web** : tunnelées par le relais (HTTP via `/r/<ID>/`).
- **Flux d'écran (média)** : WebRTC pair-à-pair. Le moteur `tailrtc` récupère
  désormais une **adresse publique via STUN** (candidat `srflx`) et le client web
  configure des serveurs STUN : la connexion média traverse Internet en direct
  quand les NAT le permettent (majorité des box/routeurs domestiques).
  Uniquement les NAT « symmetric » des deux côtés peuvent encore l'empêcher.

## Composants

| Fichier | Rôle |
| --- | --- |
| `relay-server.mjs` | Serveur relais : page d'accueil (saisie de l'ID), `/status`, tunnel `/r/<ID>/` vers l'hôte |
| `connector.mjs` | Connecteur installé chez le client : enregistre l'ID, ouvre les tunnels vers le serveur local Technic Remote |
| `technic-direct-connector.service` | Unité systemd pour le connecteur (Linux) |

Sans dépendance npm : Node.js ≥ 18 suffit (`node connector.mjs --help` inutile,
voir usage plus bas).

## 1. Déployer le relais (côté Technic Informatique)

Sur un VPS avec un nom de domaine (ex. `assistance.technic-informatique.fr`) :

```bash
# Node.js >= 18 requis
node relay-server.mjs \
  --public-port 8446 \
  --control-port 8447 \
  --cert /etc/letsencrypt/live/assistance.technic-informatique.fr/fullchain.pem \
  --key  /etc/letsencrypt/live/assistance.technic-informatique.fr/privkey.pem \
  --host-token "JETON-SECRET-DE-VOTRE-ENTREPRISE"
```

- `--cert/--key` : active TLS sur les deux ports (Let's Encrypt). Sans eux, le
  port public est en HTTP brut (à réserver aux tests) et le port de contrôle
  n'est **pas chiffré**.
- `--host-token` : impose le jeton aux connecteurs ; sans lui, l'enregistrement
  des IDs est ouvert (quiconque peut réserver un ID). **À définir en production.**

Ouvrez les ports TCP 8446 et 8447 dans le pare-feu du VPS.

Variante derrière un reverse proxy (Caddy/nginx) : lancez le relais sans
`--cert/--key` (HTTP) et proxifiez le 443 public vers `--public-port` avec le
buffering désactivé :

```
# Caddyfile
assistance.technic-informatique.fr {
  reverse_proxy 127.0.0.1:8446 {
    flush_interval -1
  }
}
```

(le port de contrôle 8447 doit rester joignable directement par les connecteurs.)

Vérification : `https://<relais>/status` renvoie la liste des IDs en ligne.

## 2. Installer le connecteur chez le client

Prérequis : Technic Remote host installé et **mode Direct activé**
(`technic-remote direct on` — écoute HTTP locale `127.0.0.1:7444` avec jeton),
et Node.js ≥ 18.

```bash
node connector.mjs --relay assistance.technic-informatique.fr:8447 --tls
```

Au premier lancement, un **ID unique** (10 chiffres) est généré et mémorisé dans
`~/.technic-remote/direct.json` (avec le jeton du connecteur) : la machine
conserve le même ID après redémarrage. L'ID s'affiche en clair dans la console
et doit être reporté sur l'ordinateur du client (autocollant, panneau, etc.).

Options utiles :

| Option | Rôle |
| --- | --- |
| `--id 1234567890` | Fixer l'ID (sinon généré) |
| `--local-port N` | Port du serveur Technic Remote local (défaut 7444) |
| `--tls` | Connexion chiffrée vers le relais (si le relais a un certificat) |
| `--relay-public https://...` | URL publique du relais pour les visionneuses (ex. `https://assistance.technic-informatique.fr`). Enregistrée dans `direct.json` et utilisée par l'app Technic Remote pour le bouton « Se connecter à un ID » ; sans elle, l'app déduit l'URL du port de contrôle (8447 → 8446) |
| `--config chemin.json` | Emplacement du fichier de configuration |

**Affichage dans l'app** : depuis la v2.5.1, l'application Technic Remote lit
`~/.technic-remote/direct.json` et affiche l'ID unique de la machine directement
dans l'onglet **LAN / VPN (Direct)**, avec un champ « Se connecter à un ID »
pour rejoindre un ordinateur distant depuis le relais. Si le connecteur n'a
jamais été lancé, l'app pré-crée le fichier avec un ID stable ; configurez le
relais via `--relay` (et idéalement `--relay-public`) pour activer la
connexion par ID.

Linux : `technic-direct-connector.service` (systemd) démarre le connecteur en
continu. Windows : créez une tâche planifiée « Au démarrage de session » qui
lance `node.exe connector.mjs --relay ... --tls`, ou utilisez NSSM pour un vrai
service.

## 3. Prendre la main (côté technicien)

1. Ouvrir `https://assistance.technic-informatique.fr/`.
2. Saisir l'ID du client (ex. `1234567890`) → « Se connecter ».
3. La session s'ouvre : c'est l'interface web habituelle de Technic Remote,
   servie par l'ordinateur du client à travers le relais.
4. Si l'hôte est en mode Direct avec jeton de session, l'interface demande le
   **jeton Direct** de la machine du client (comme en LAN) : c'est voulu — l'ID
   seul ne donne jamais l'accès.

## Dépannage

**Le navigateur affiche « Impossible de trouver l'adresse IP du serveur
tic-xxxxxx »** (URL du type `http://tic-xxxxxx:8446/r/TIC-XXXXXX/`) : l'adresse
enregistrée comme **relais** ne correspond à aucun serveur déployé. Causes
fréquentes, dans l'ordre :

1. **Le relais officiel n'est pas (encore) déployé ou joignable.** L'adresse du relais est désormais hardcodée dans l'application (`assistance.technic-informatique.fr`, contrôle `:8447`, public `:8446`) : le serveur `relay-server.mjs` doit être joignable à ce nom de domaine avec les ports 8446 et 8447 ouverts.
2. **Aucun relais n'a été déployé.** La connexion par ID *exige* un serveur
   `relay-server.mjs` joignable des deux PC — sur un VPS public avec un nom de
   domaine (usage réel), ou, pour un simple test entre 2 PC du même réseau :
   lancez le relais sur l'un des PC (`node relay-server.mjs`) et démarrez les
   connecteurs des deux PC avec `--relay 192.168.1.20:8447 --relay-public
   http://192.168.1.20:8446` (sans champ Relais dans l'UI, le relais se
   configure par ligne de commande ou en éditant `direct.json`).
3. **Le relais tourne mais les ports sont fermés** : le connecteur se connecte
   au port de contrôle 8447, le navigateur utilise le port public 8446 —
   les deux doivent être ouverts dans le pare-feu du serveur relais.

Depuis v2.5.2, l'app **vérifie le relais avant d'ouvrir le navigateur** :
si l'adresse est introuvable ou le serveur injoignable, un message clair
s'affiche dans la fenêtre de connexion et le champ Relais est pré-rempli pour
correction, au lieu d'ouvrir une page d'erreur dans le navigateur.

Rappel du chemin complet d'une session par ID (les 3 éléments doivent être en
place) :

```
PC client  : Technic Remote host en mode Direct (port 7444)
             + connector.mjs lancé avec --relay <relais>:8447 [--tls]
Serveur    : relay-server.mjs joignable sur 8446 (public) et 8447 (contrôle)
Technicien : app → « Se connecter à un ID » → champ Relais = <relais>
```

## Sécurité — synthèse

- Le connecteur n'ouvre **que des connexions sortantes** : rien n'est exposé
  sur la box du client.
- Le média reste chiffré de bout en bout (DTLS/SRTP WebRTC).
- L'ID n'est pas un secret : l'accès réel reste protégé par l'authentification
  de l'hôte (jeton de session Direct Network).
- Avec `--host-token`, seuls vos connecteurs peuvent s'enregistrer sur le
  relais ; le relais ne voit que du trafic chiffré si TLS est activé sur les
  deux ports.
- Le relais voit les requêtes HTTP traverser (si le port de contrôle est en
  TLS, elles sont chiffrées sur la jambe relais↔client ; la jambe
  technicien↔relais est en HTTPS). Hébergez le relais sur un serveur dont vous
  avez le contrôle.

## Limites connues

- NAT « symmetric » des deux côtés + relais sans relais média : le pair-à-pair
  peut échouer (rare sur des liaisons domestiques). Un relais média (TURN-like)
  est une extension future naturelle du serveur relais.
- Le connecteur requiert Node.js ≥ 18 sur la machine cliente (livrable en
  binaire autonome avec `pkg`/`bun build --compile` si besoin).
