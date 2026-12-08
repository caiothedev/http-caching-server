# ARQUITETURA - ᴘᴛ

Este documento descreve como o proxy é organizado, como uma requisição percorre o sistema e quais decisões de projeto foram tomadas.

- [Como rodar](README.pt-br.md)
- [English version](ARCHITECTURE.en.md)

## 1. Visão geral

O proxy é um único processo C++17 com I/O totalmente assíncrono sobre Boost.Asio. Ele aceita conexões de clientes HTTP/1.1, encaminha requisições para servidores de origem, guarda respostas num cache em memória segundo a RFC 9111 e cria túneis TCP para `CONNECT` (HTTPS).

```mermaid
flowchart LR
    C[Cliente<br/>curl / navegador] -- HTTP/1.1 --> S

    subgraph Proxy [http_proxy]
        A[Server<br/>acceptor] --> S[Session<br/>uma por conexão]
        S <--> HC[(HttpCache<br/>LRU + RFC 9111)]
        S --> U[UpstreamExchange]
        S --> T[Tunnel]
    end

    U -- HTTP/1.1 --> O[Servidor de origem]
    T -- bytes TCP --> O2[Servidor HTTPS]
```

## 2. Camadas e módulos

O código fica em `src/`, dividido em camadas que só dependem das camadas abaixo:

```
main.cpp          CLI, io_context, pool de threads, sinais
   │
proxy/            rede: aceitar, sessões, origem, túneis, timeouts
   │
cache/            política de cache (RFC 9111) e LRU
   │
http/             mensagens, parser, URLs, datas (sem I/O)
   │
util/             strings, base64, logger
```

| Módulo | Arquivos | Responsabilidade |
| --- | --- | --- |
| `util` | `strings.hpp`, `logger.*` | utilitários de string (trim, comparação sem case, parse de inteiros) e logger thread-safe com macros `LOG_*` que só avaliam a expressão quando o nível está ativo |
| | `base64.hpp` | decodificação/codificação base64 estrita para credenciais `Basic` |
| `http` | `message.*` | `Headers` (ordenados, busca sem diferenciar maiúsculas, duplicatas preservadas), `Request`, `Response`, serialização, remoção de headers *hop-by-hop* |
| | `parser.*` | parser HTTP/1.1 incremental (RFC 9112) para requisições e respostas |
| | `url.*` | parsing de URLs `http://` absolutas, `host:porta` do CONNECT, normalização e resolução de referências relativas |
| | `date.*` | parsing/formatação de datas HTTP (IMF-fixdate, RFC 850, asctime) |
| `cache` | `lru_cache.hpp` | `LruCache<K,V>` genérico limitado por custo total, O(1) |
| | `cache_control.*` | parsing das diretivas `Cache-Control` |
| | `http_cache.*` | `HttpCache`: decide o que armazenar, frescor, idade, revalidação, `Vary` |
| `proxy` | `config.*` | `Config` e parsing da linha de comando |
| | `access.*` | `AccessPolicy`: lista de hosts de destino permitidos e filtro de endereços não públicos; `ClientPolicy` e `IpNetwork`: lista de clientes permitidos (CIDR) e limite de conexões por cliente |
| | `auth.*` | `Credentials`: leitura do arquivo `usuario:senha` e verificação `Basic` em tempo constante |
| | `server.*` | `Server` (acceptor, admissão de clientes, recusas `403`/`503`, *backoff* no accept), `ProxyContext` (estado compartilhado) e `ConnectionSlot` (uma conexão admitida) |
| | `session.*` | `Session`: ciclo de vida de uma conexão de cliente |
| | `upstream.*` | `UpstreamExchange`: uma troca requisição/resposta com a origem, em streaming |
| | `upstream_pool.*` | `UpstreamPool`: conexões keep-alive ociosas com as origens, compartilhadas por todas as sessões |
| | `tunnel.*` | `Tunnel`: relay bidirecional de bytes para CONNECT |
| | `deadline.hpp` | `Deadline`: watchdog de inatividade sobre um `steady_timer` |

O CMake compila tudo exceto `main.cpp` na biblioteca estática `proxy_core`; o executável `http_proxy` e os testes `proxy_tests` linkam contra ela.

## 3. Modelo de concorrência

```mermaid
flowchart TB
    subgraph io_context
        direction LR
        T1[thread 1] & T2[thread 2] & TN[thread N] --> Q[(fila de handlers)]
    end
    Q --> SA[strand da sessão A]
    Q --> SB[strand da sessão B]
    Q --> SC[strand da sessão C]
    SA & SB & SC --> M{{mutex}} --> HC[(HttpCache)]
```

- **Um `io_context`, N threads.** `main.cpp` cria um pool (padrão: uma thread por CPU) em que todas as threads chamam `io.run()` e executam qualquer handler pronto.
- **Um *strand* por conexão.** O `Server` aceita cada socket já associado a um `make_strand(io)`. Todos os handlers de uma `Session`, do seu `UpstreamExchange`, do seu `Tunnel` e dos seus `Deadline` rodam serializados nesse strand. Por isso o estado da sessão **não precisa de locks**, enquanto sessões diferentes rodam em paralelo.
- **Estado compartilhado mínimo.** O que é comum a todas as sessões fica em `ProxyContext`:
  - `Config` (somente leitura após o início);
  - `HttpCache`, protegido internamente por um `std::mutex`;
  - `UpstreamPool`, conexões ociosas com as origens, protegido pelo próprio mutex;
  - a contagem de conexões por cliente (`--max-connections-per-client`), atrás de um mutex;
  - `ProxyStats`, contadores `std::atomic`.
- **Entradas imutáveis.** O cache guarda `std::shared_ptr<const CacheEntry>`. Uma sessão que obteve uma entrada pode continuar usando-a fora do lock, mesmo que outra thread a substitua ou a remova do cache.
- **Tempo de vida por `shared_from_this`.** `Session`, `UpstreamExchange` e `Tunnel` são mantidos vivos pelas operações assíncronas pendentes, que capturam um `shared_ptr`. Quando a última operação termina, o objeto é destruído.

## 4. Admissão de uma conexão

`Server::admit` decide, antes de ler qualquer byte, se um socket aceito ganha uma `Session`:

1. o endereço do cliente (IPv6 mapeado de IPv4 normalizado para IPv4) precisa estar em `--allow-clients`, senão `403`;
2. precisa haver uma vaga global livre (`--max-connections`), senão `503`;
3. com `--max-connections-per-client`, o cliente precisa estar abaixo do seu limite, senão `503`.

As recusas são escritas por um pequeno objeto `Rejection` que espera o cliente fechar (ou 1 s) para que a resposta não seja destruída por um reset TCP; no máximo 64 ficam em andamento, e as conexões além disso são fechadas na hora. Uma conexão admitida é representada por um `ConnectionSlot`, cujo destrutor libera as contagens global e por cliente. A `Session` é dona dele e, quando a conexão vira um túnel CONNECT, o entrega ao `Tunnel`, então um túnel continua contando nos dois limites até fechar.

## 5. Ciclo de vida de uma requisição

```mermaid
sequenceDiagram
    participant C as Cliente
    participant S as Session
    participant H as HttpCache
    participant U as UpstreamExchange
    participant O as Origem

    C->>S: GET http://host/path HTTP/1.1
    S->>S: RequestParser.feed()
    S->>H: lookup(chave, req)
    alt Fresh
        H-->>S: entrada
        S-->>C: 200 + Age, X-Cache: HIT
    else NeedsValidation (stale ou no-cache)
        H-->>S: entrada antiga
        S->>U: GET /path + If-None-Match / If-Modified-Since
        U->>O: conexão do pool ou nova
        O-->>U: 304 Not Modified
        U-->>S: resposta
        S->>H: refresh()
        S-->>C: 200, X-Cache: REVALIDATED
    else Miss
        S->>U: GET /path
        U->>O: requisição
        O-->>U: 200 OK
        U-->>S: headers, depois pedaços do corpo
        S->>H: store() se armazenável
        S-->>C: 200, X-Cache: MISS (em streaming)
    end
```

Passo a passo em `Session`:

1. **Leitura** (`do_read` / `on_read`): bytes lidos vão para `pending_`, e o parser consome só o que pertence à mensagem atual. O que sobra fica guardado para a próxima requisição (*pipelining*) ou para o túnel. Um `Deadline` separado (`--header-timeout`) corre desde a conexão, ou desde o primeiro byte de cada requisição seguinte, até a seção de headers ficar completa: headers incompletos recebem `408`, e uma conexão que não enviou nada é fechada.
2. **`Expect: 100-continue`**: quando os headers chegam com esse token, a sessão responde `100 Continue` ela mesma e remove o header antes de encaminhar.
3. **Despacho** (`handle_request`):
   - com `--auth-file`, toda requisição exceto as em *origin-form* (CONNECT incluído) precisa trazer credenciais `Proxy-Authorization: Basic` válidas, senão `407` com `Proxy-Authenticate`;
   - `CONNECT` → `handle_connect`;
   - alvo em *origin-form* (`/...`) → `handle_local` (só `GET /__proxy/stats`, sujeito a `--stats`: `404` quando desligado, `401` com `WWW-Authenticate` quando as credenciais são exigidas e não vieram);
   - esquema diferente de `http` → `400`;
   - header `Via` com o token do proxy → `508` (loop);
   - `GET` não condicional com cache ativo → consulta o `HttpCache`.
4. **Encaminhamento** (`forward`): monta a requisição para a origem em *origin-form*, remove headers *hop-by-hop* e `Expect`, reescreve `Host`, adiciona validadores se estiver revalidando, e acrescenta `Via`. `Connection: close` só é enviado quando o pool está desativado (`--pool-size 0`); caso contrário a conexão pode voltar para o `UpstreamPool` depois da troca.
5. **Resposta da origem** (`on_upstream`):
   - `304` para uma revalidação → `HttpCache::refresh` mescla os headers e a entrada atualizada é servida;
   - `GET` → `HttpCache::store` (se a política permitir; se não, uma entrada antiga é invalidada);
   - método inseguro (`POST`, `PUT`, `DELETE`, ...) com status `< 400` → invalida a URI alvo e as URIs de `Location`/`Content-Location` da mesma origem.
6. **Escrita**: uma resposta da origem em streaming é repassada pedaço a pedaço (uma escrita no cliente por pedaço, então um cliente lento desacelera a origem), reenquadrada como `chunked` quando o tamanho é desconhecido. Respostas completas (hits do cache, erros, estatísticas) passam por `send_response`, que remove headers *hop-by-hop* (exceto em respostas geradas pelo próprio proxy, como o `407`), faz o framing com `Content-Length`, adiciona `Via`, `X-Cache` e `Connection`, registra a linha de log e escreve o corpo em blocos de 64 KiB; cada bloco estende o timeout de inatividade, então um cliente que continua lendo recebe a resposta inteira e um que para de ler é desconectado.
7. **Keep-alive**: se o cliente quer manter a conexão, `on_write` volta a `process()`, que pode já ter outra requisição em `pending_`.
8. **Vigiando o cliente enquanto ocupada**: enquanto a origem responde (ou uma resposta está sendo escrita), a sessão mantém uma leitura pendente no socket do cliente. Os bytes que chegam são apenas guardados (até 64 KiB) para a próxima requisição em *pipelining*; EOF ou erro significam que o cliente foi embora, então a troca com a origem é cancelada e contada em `client_aborts`. Se um CONNECT vier depois de uma requisição em *pipelining* com essa leitura ainda pendente, `start_tunnel` a cancela e só entrega o socket ao `Tunnel` depois que a leitura termina, sem perder bytes.

### CONNECT

```mermaid
sequenceDiagram
    participant C as Cliente
    participant S as Session
    participant T as Tunnel
    participant O as Origem

    C->>S: CONNECT host:443
    S->>S: porta está em --connect-ports?
    S->>O: resolve + connect
    S-->>C: 200 Connection Established
    S->>T: entrega os dois sockets + bytes pendentes
    loop até os dois lados terminarem ou timeout
        C->>T: bytes (TLS)
        T->>O: bytes
        O->>T: bytes
        T->>C: bytes
    end
```

Depois do `200 Connection Established`, a `Session` se marca como encerrada e passa os dois sockets para um `Tunnel`. O túnel copia bytes nas duas direções com buffers de 16 KiB. Quando um lado envia EOF, o túnel faz `shutdown(send)` no outro (*half-close*) e continua a outra direção até ela também terminar. O tráfego é criptografado e nunca é cacheado.

## 6. Parser HTTP

`http::ParserBase` é uma máquina de estados incremental, compartilhada por `RequestParser` e `ResponseParser`:

```
StartLine → Header → ┬─ (sem corpo) ─────────────────────────→ Done
                     ├─ FixedBody (Content-Length) ──────────→ Done
                     ├─ ChunkSize ⇄ ChunkData → ChunkDataEnd
                     │       └─ (chunk 0) → Trailer ─────────→ Done
                     └─ UntilClose (só respostas) ─ finish() → Done
```

- `feed(data)` devolve quantos bytes consumiu; o chamador guarda o resto.
- Corpos *chunked* são decodificados, então a mensagem final não depende de `Transfer-Encoding`.
- Proteção contra *request smuggling*: `Transfer-Encoding` prevalece sobre `Content-Length`, que é descartado; `Content-Length` inválido ou com valores divergentes gera erro, assim como um *transfer-coding* desconhecido numa requisição.
- `ResponseParser` conhece o método da requisição: respostas a `HEAD`, `1xx`, `204` e `304` não têm corpo; respostas `1xx` intermediárias são descartadas.
- Limites (`ParserLimits`): 64 KiB de linha inicial + headers, 100 headers, e corpo de requisição de até `--max-body` (8 MiB por padrão). Corpos de resposta são processados em modo streaming, então seu tamanho não é limitado; só a cópia guardada para o cache é limitada por `--max-object`.

## 7. Cache

### Estrutura

`HttpCache` combina uma `LruCache<std::string, EntryPtr>` com a política da RFC 9111. A chave é a URL absoluta normalizada (`http::Url::to_string()`). O custo de cada entrada é o tamanho aproximado em bytes de headers + corpo. A `LruCache` usa uma `std::list` (ordem de uso) e um `std::unordered_map` apontando para os nós, com `get`/`put` em O(1). Ao passar do limite, remove as entradas usadas há mais tempo.

### O que pode ser armazenado (`is_storable`)

Uma resposta só é guardada se:

- a requisição é `GET` e não tem `Cache-Control: no-store`;
- o status não é `1xx`, `206` ou `304`;
- a resposta não tem `no-store` nem `private`;
- requisições com `Authorization` só se a resposta tiver `public`, `s-maxage` ou `must-revalidate`;
- `Vary: *` nunca é guardado;
- respostas com `Set-Cookie` só com `public`;
- há informação de frescor explícita (`max-age`, `s-maxage`, `Expires`) **ou** o status é cacheável por padrão e há validadores (`ETag`/`Last-Modified`);
- o tamanho não passa de `--max-object`.

### Frescor e idade

- **Tempo de vida** (`freshness_lifetime`): `s-maxage` > `max-age` > `Expires − Date` > heurística de 10% de `Date − Last-Modified`, limitada a 24 h.
- **Idade** (`current_age`): segue a RFC 9111 §4.2.3, combinando o header `Age` recebido, a diferença entre `Date` e o horário da resposta, e o tempo que a entrada está no cache.
- **Diretivas da requisição**: `no-cache` e `Pragma: no-cache` forçam revalidação; `max-age` e `min-fresh` restringem; `max-stale` permite servir conteúdo vencido, exceto quando a resposta tem `must-revalidate`, `proxy-revalidate` ou `s-maxage`; `only-if-cached` devolve `504` em caso de miss.

### Revalidação

Quando `lookup` retorna `NeedsValidation`, a sessão envia `If-None-Match` (do `ETag`) e/ou `If-Modified-Since` (do `Last-Modified`). Um `304` é mesclado na entrada antiga por `refresh` (RFC 9111 §4.3.4), que substitui os headers atualizados e recalcula idade e frescor. Qualquer outro status substitui ou invalida a entrada. Requisições que já vêm condicionais do cliente são apenas repassadas.

### `Vary`

A entrada guarda os valores dos headers da requisição nomeados em `Vary`. Um `lookup` só é aceito se a nova requisição tiver os mesmos valores; caso contrário é tratado como miss.

## 8. Timeouts

Todos os timeouts usam `Deadline`, um watchdog com um único `steady_timer` por objeto. Em vez de cancelar e reprogramar o timer a cada operação de I/O, o dono só chama `extend()` para empurrar o prazo; quando o timer dispara, ele compara o relógio com o prazo atual e expira ou volta a esperar. O estado do timer fica num bloco compartilhado capturado pelo handler, então o dono pode ser destruído com uma espera cancelada ainda na fila.

| Onde | Timeout | Padrão | Efeito ao expirar |
| --- | --- | --- | --- |
| `Session` | `--idle-timeout` | 60 s | fecha a conexão do cliente ocioso; suspenso enquanto a origem responde, estendido a cada bloco escrito |
| `Session` | `--header-timeout` | 15 s | `408` para uma seção de headers incompleta; fecha uma conexão que não enviou nada |
| `UpstreamExchange` | `--timeout` | 30 s | limite absoluto até os headers da resposta, mais limite de inatividade enquanto espera dados da origem; o cliente recebe `504` (ou a resposta é cortada se já começou) |
| `UpstreamPool` | `--pool-idle-timeout` | 15 s | fecha uma conexão ociosa do pool |
| `Session` (encerramento) | `--timeout` | 30 s | depois de SIGINT/SIGTERM, corta uma resposta que ainda está em streaming ou sendo escrita |
| `Session` (CONNECT) | `--timeout` | 30 s | limita resolve + connect do túnel |
| `Tunnel` | `--tunnel-timeout` | 300 s | fecha os dois lados do túnel ocioso |

## 9. Decisões e limitações

- **Cache só em memória.** O conteúdo é perdido ao reiniciar.
- **Controle de acesso opcional e simples.** A autenticação (`--auth-file`) usa HTTP Basic sobre a conexão sem criptografia do cliente, com um único arquivo estático de credenciais lido na inicialização; as restrições de clientes são por endereço IP. Tudo vem desligado por padrão, e por isso o proxy escuta em `127.0.0.1` por padrão.
- **Fim de entrada do cliente durante uma requisição é tratado como desistência**, como no padrão `half_closed_clients off` do Squid. Clientes que fazem *half-close* depois de enviar a requisição não recebem a resposta.
- **Sem interceptação TLS.** HTTPS só passa por túnel, sem cache.
- **Apenas HTTP/1.x.** Não há suporte a HTTP/2 ou HTTP/3.

Possíveis evoluções: cache em disco, `stale-while-revalidate`, senhas com hash e recarga do arquivo de credenciais, TLS do lado do cliente e métricas no formato Prometheus.

## Timeouts da origem

Cada troca com a origem possui dois prazos independentes, configurados por `--timeout`: um prazo absoluto, iniciado antes da resolução DNS, nunca estendido e encerrado quando os headers da resposta chegam, e um prazo de inatividade, renovado somente quando uma etapa termina ou chegam bytes da resposta. Uma origem que envia os headers aos poucos não mantém a troca ativa além do prazo absoluto; um corpo que continua progredindo pode levar mais tempo, mas um corpo que trava por `--timeout` é cortado.

by caiothedev<br />
#architecture