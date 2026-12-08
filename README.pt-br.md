# SERVIDOR PROXY DE CACHING HTTP - ᴘᴛ

Um servidor proxy HTTP com sistema de cache desenvolvido em C++ como projeto de estudos, com foco em programação de redes, comunicação via sockets TCP, concorrência e gerenciamento de requisições HTTP.

## Objetivos

- Desenvolver um servidor proxy de cache HTTP em C++ capaz de processar requisições dos tipos GET, POST e CONNECT.
- Utilizar programação com sockets TCP baseada na biblioteca Boost para o envio e recebimento de pacotes, e tratar requisições simultâneas provenientes de diferentes origens por meio de multithreading.
- Compreender os fundamentos dos protocolos HTTP/1.1 e TCP/IP.

## Stack

- **C++17**
- **Boost.Asio**: I/O assíncrono sobre sockets TCP, com um `io_context` executado por um pool de threads e um *strand* por conexão
- **CMake** (≥ 3.16)
- **Catch2 v3**: testes unitários, baixado automaticamente pelo CMake

## Funcionalidades

- **GET / POST / PUT / DELETE / ...**: requisições em formato absoluto (`GET http://host/path HTTP/1.1`) são encaminhadas para a origem no formato de origem (*origin form*)
- **CONNECT**: túnel TCP bidirecional (HTTPS) com fechamento parcial (*half-close*) e tempo limite de inatividade (*idle timeout*); as portas permitidas são configuráveis ​​(padrão: 443)
- **Respostas em streaming com *backpressure***: o corpo é repassado ao cliente enquanto chega, um pedaço por escrita, então respostas de qualquer tamanho passam com memória limitada e os primeiros bytes chegam ao cliente na hora; corpos `chunked` ou delimitados pelo fechamento são reenquadrados como `chunked` para clientes HTTP/1.1
- **Pool de conexões keep-alive com as origens**: conexões ociosas são reaproveitadas (`--pool-size`, `--pool-idle-timeout`); só requisições idempotentes usam uma conexão do pool, e são repetidas uma vez numa conexão nova se a origem a fechou nesse meio-tempo
- **Hits do cache sem cópia**: o corpo é escrito direto da entrada do cache com I/O *scatter/gather*
- **Analisador (*parser*) HTTP/1.1 incremental implementado manualmente**: suporta `Content-Length`, codificação por blocos (*chunked encoding*), corpos lidos até o fechamento da conexão, respostas intermediárias (1xx), *pipelining*, validação rigorosa de CRLF/cabeçalhos e limites de tamanho
- O suporte a codificações de transferência (*transfer coding*) é intencionalmente limitado apenas ao tipo `chunked`; combinações de `Transfer-Encoding` não suportadas ou ambíguas são rejeitadas
- O cabeçalho `Expect` suporta apenas o valor `100-continue`; outras expectativas resultam em um erro `417 Expectation Failed`
- Atualizações de protocolo HTTP (`101 Switching Protocols` / `Upgrade`) não são suportadas e são explicitamente rejeitadas
- Respostas do tipo `205 Reset Content` são validadas como não contendo corpo e são estruturadas com `Content-Length: 0`
- **Cache em memória (RFC 9111)**:
  - LRU limitado por bytes, com tamanho máximo por objeto
  - `Cache-Control` (`max-age`, `s-maxage`, `no-store`, `no-cache`, `private`, `public`, `must-revalidate`, `max-stale`, `min-fresh`, `only-if-cached`), `Expires`, `Pragma: no-cache`
  - Cálculo de idade (`Age`) e frescor heurístico via `Last-Modified`
  - Revalidação com `If-None-Match` / `If-Modified-Since` e atualização via `304 Not Modified`
  - Suporte a `Vary`; invalidação após POST/PUT/DELETE bem-sucedidos
  - Respostas obsoletas são servidas quando a origem está inacessível ou responde 5xx (RFC 9111 §4.2.4/§4.3.3), exceto se `must-revalidate`/`no-cache` proibirem; limitado por `--max-stale-on-error`
  - Requisições `HEAD` são respondidas a partir de respostas `GET` frescas do cache
  - Header `X-Cache: HIT | MISS | REVALIDATED | STALE` nas respostas
- Keep-alive com o cliente, `Expect: 100-continue`, remoção de headers *hop-by-hop*, `Via`, detecção de loop
- Limites de conexões simultâneas de clientes (incluindo túneis CONNECT) e de tamanho por corpo, com orçamento agregado de 128 MiB para corpos em trânsito; clientes acima do limite recebem `503 Service Unavailable` com `Retry-After`
- Política de acesso a destinos: lista de hosts permitidos (`--allow-hosts`, com curingas `*.example.com`) e recusa opcional de endereços de loopback/privados/link-local após a resolução DNS (`--block-private`), tanto no encaminhamento quanto no CONNECT
- Controle de acesso de clientes: lista de endereços/redes permitidos (`--allow-clients`, ex.: `10.0.0.0/8,::1`; os demais recebem `403`) e limite de conexões por cliente (`--max-connections-per-client`, `503` acima dele)
- **Autenticação no proxy**: `Proxy-Authorization: Basic` conferido contra um arquivo `usuario:senha` (`--auth-file`); credenciais ausentes ou erradas recebem `407 Proxy Authentication Required`, tanto no encaminhamento quanto no CONNECT
- Timeout de headers da requisição (`--header-timeout`): um cliente que envia os headers aos poucos (*slowloris*) recebe `408` e uma conexão que não envia nada é fechada, então sockets ociosos não seguram as vagas de conexão
- Respostas grandes (inclusive hits do cache) são escritas em blocos de 64 KiB, então um cliente lento que continua lendo não é cortado pelo timeout de inatividade, e um que para de ler é
- Um cliente que desconecta enquanto a origem ainda responde cancela a troca com a origem
- Erros de `accept` como `EMFILE` são repetidos com *backoff* exponencial em vez de entrar em loop
- Prazos separados de duração total e de inatividade para trocas com a origem, além de timeouts de cliente ocioso e de túnel
- Encerramento gracioso via SIGINT/SIGTERM: interromper o aceite de novos clientes, concluir respostas HTTP em andamento e fechar túneis CONNECT ativos
- Endpoint de estatísticas: `GET /__proxy/stats` (JSON), público, desligado ou protegido por senha (`--stats on|off|auth`; protegido por padrão quando `--auth-file` é usado)

## Build

Dependências (Ubuntu/Debian):

```bash
sudo apt install build-essential cmake libboost-dev
```

Compilar e rodar os testes:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
scripts/smoke_test.sh build/http_proxy         # teste ponta a ponta
scripts/integration_test.sh build/http_proxy   # revalidação, Vary, CONNECT, timeouts, autenticação...
```

Build com AddressSanitizer/UBSan (recomendado durante o desenvolvimento):

```bash
cmake -S . -B build-asan -DPROXY_ENABLE_SANITIZERS=ON
cmake --build build-asan -j
```

## Uso

```bash
./build/http_proxy --port 8080 --threads 4 --cache-size 128
```

```bash
# primeira requisição: X-Cache: MISS; segunda: X-Cache: HIT
curl -x http://127.0.0.1:8080 -i http://example.com/

# HTTPS passa por um túnel CONNECT (não é cacheado)
curl -x http://127.0.0.1:8080 https://example.com/

# estatísticas
curl http://127.0.0.1:8080/__proxy/stats
```

Com autenticação e restrição de clientes:

```bash
printf 'alice:s3cret\n' > users.txt
./build/http_proxy --listen 0.0.0.0 --auth-file users.txt \
  --allow-clients 192.168.0.0/16,127.0.0.1 --max-connections-per-client 4 --block-private

curl -x http://127.0.0.1:8080 -U alice:s3cret http://example.com/   # credenciais do proxy
curl -u alice:s3cret http://127.0.0.1:8080/__proxy/stats            # estatísticas protegidas
```

Execute `./build/http_proxy --help` para ver todas as opções. Por padrão o proxy escuta só em `127.0.0.1`. Use `--listen 0.0.0.0` com cuidado: um proxy aberto pode ser usado por qualquer pessoa da rede. Ao expô-lo, exija credenciais (`--auth-file`), restrinja clientes (`--allow-clients`) e destinos (`--allow-hosts`, `--block-private`) e adicione regras de firewall. Credenciais Basic trafegam sem criptografia entre cliente e proxy, então use-as só em redes confiáveis.

## Arquitetura

```
src/
├── main.cpp              # CLI, io_context + pool de threads, sinais
├── util/                 # strings, base64, logger thread-safe
├── http/                 # mensagens, parser incremental, URLs, datas HTTP
├── cache/                # LruCache<K,V>, Cache-Control, política RFC 9111 (HttpCache)
└── proxy/
    ├── config            # opções de linha de comando
    ├── access            # políticas de destino e de clientes (hosts, endereços privados, redes)
    ├── auth              # credenciais Basic (--auth-file)
    ├── server            # acceptor, limites de conexão; cada conexão ganha seu próprio strand
    ├── session           # ciclo de vida de uma conexão de cliente
    ├── upstream          # uma troca request/response com a origem
    ├── upstream_pool     # conexões keep-alive ociosas com as origens
    ├── tunnel            # relay de bytes do CONNECT
    └── deadline.hpp      # watchdog de timeout baseado em steady_timer
tests/                    # testes unitários Catch2 e testes de integração do proxy no mesmo processo
```

Fluxo de uma requisição: `Session` lê e faz o parse → consulta o `HttpCache` → *hit*: responde direto; *stale*: envia uma requisição condicional; *miss*: `UpstreamExchange` pega uma conexão do pool ou conecta na origem → os headers e os primeiros bytes do corpo vão para o cliente na hora e o resto é repassado pedaço a pedaço (uma cópia é mantida para o cache enquanto couber em `--max-object`) → a resposta é armazenada se a política permitir.

O `HttpCache` é compartilhado entre threads e protegido por mutex. Todo o resto do estado pertence a uma única sessão, cujos handlers rodam serializados no strand dela.

## Documentação

- [Como compilar, rodar e testar](docs/README.pt-br.md): pré-requisitos, opções do CMake e da CLI, exemplos de uso, códigos de erro e solução de problemas
- [Arquitetura](docs/ARCHITECTURE.pt-br.md): camadas, modelo de concorrência, ciclo de vida de uma requisição, parser, política de cache e timeouts
- [Como contribuir](CONTRIBUTING.pt-br.md): padrões de código, testes, commits e pull requests

O [CI](.github/workflows/ci.yml) compila com GCC e Clang (Release e Debug com ASan/UBSan), verifica a formatação das linhas alteradas com `clang-format` e roda os testes unitários, o smoke test e o teste de integração em todo push na `main` e em todo pull request.

by caiothedev<br />
#http #server #c++ #proxy #cache