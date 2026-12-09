# SwitchPresence-OVL

Overlay Tesla / Ultrahand (`.ovl`) em **C++17** para Nintendo Switch que detecta o jogo ativo (`pmdmnt`/`pminfo`/`ns`), reutiliza automaticamente a conta/sessão do Discord já configurada pelo **CardsNX** no cartão SD (com fallback em `config.ini`) e envia o status via **HTTP POST (JSON)** em uma thread dedicada com buffers enxutos de socket.

---

## Instalação no Nintendo Switch

1. Copie **`SwitchPresence-OVL.ovl`** para:
   ```text
   sdmc:/switch/.overlays/SwitchPresence-OVL.ovl
   ```
2. Copie o arquivo de exemplo **`config.ini`** para:
   ```text
   sdmc:/config/SwitchPresence-OVL/config.ini
   ```
3. Edite `webhook_url` no `config.ini` apontando para o seu **Discord Webhook** ou para um servidor/bot local na rede (ex.: `http://192.168.15.10:8080/presence`).
4. Abra o menu **Ultrahand / Tesla** (`L + D-Pad Baixo + R3`) e selecione **SwitchPresence-OVL**.

---

## Como funciona a integração com o CardsNX

O `SwitchPresence-OVL` verifica primeiro os arquivos oficiais do **CardsNX** (`ad3333m/CardsNX`) e **SwitchCord**:
- `sdmc:/config/CardsNX/discord.json` (estrutura `{ "active": "...", "accounts": [{ "id", "username", "global_name", "avatar", "token" }] }`)
- `sdmc:/config/CardsNX/discord.json.bak`
- `sdmc:/switch/SwitchCord/accounts.json`

Em seguida, faz uma varredura resiliente em:
- `sdmc:/config/CardsNX/`, `sdmc:/config/HomeNX/`, `sdmc:/switch/CardsNX/`, `sdmc:/switch/SwitchU/`, `sdmc:/CardsNX/`
- E qualquer caminho extra informado em `cardsnx_scan_paths` no `config.ini` (separado por `;` ou `,`).

### Como ajustar se sua versão do CardsNX salvar em outro caminho
Edite a chave `cardsnx_scan_paths` em `sdmc:/config/SwitchPresence-OVL/config.ini`, adicionando o diretório ou o caminho exato do arquivo:
```ini
cardsnx_scan_paths=sdmc:/config/CardsNX;sdmc:/meu/caminho/custom/discord.json
```

### Privacidade e Modos de Credencial
- O token **nunca** é impresso em logs nem exibido completo no overlay (apenas `@usuario` ou `ABCD...WXYZ`).
- **`auto_cardsnx`**: usa a conta/token encontrada no CardsNX e cai para `webhook_url` / `fallback_token` do `config.ini` se não encontrar.
- **`cardsnx_only`**: exige sessão ativa do CardsNX (mostra aviso se não localizada).
- **`manual_config`**: usa apenas os parâmetros do `config.ini`.
- O cabeçalho `Authorization` com o token só é enviado quando `mode=custom_json` **e** o destino **não** é uma URL pública de Discord Webhook.

---

## Como Compilar (MSYS2 / devkitPro)

### Pré-requisitos
Instale no **devkitPro MSYS2**:
```bash
dkp-pacman -S --noconfirm switch-dev switch-curl switch-mbedtls switch-zlib
```

### Compilar no Windows (1 clique)
Execute:
```bat
build.bat
```

### Compilar direto no MSYS2 / Linux
```bash
export DEVKITPRO=/opt/devkitpro
make -j$(nproc)
```
O binário gerado será **`SwitchPresence-OVL.ovl`**.
