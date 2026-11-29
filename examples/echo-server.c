#include <SDL3/SDL_main.h>
#include <SDL3/SDL.h>
#include <SDL3_net/SDL_net.h>

/* A connected player. The turn-based protocol on top of the byte stream is
   line-oriented: one command per line, terminated by '\n'. A command may
   arrive spread across several network updates, so each connection keeps its
   own assembly buffer; only complete commands are echoed back, to the player
   that sent them, in the order they arrived. */
typedef struct Client
{
    NET_StreamSocket *streamsocket;
    char cmd[1024];   /* partial command bytes not yet terminated by '\n' */
    int cmdlen;
} Client;

static void DestroyClient(Client *client)
{
    SDL_Log("Dropping connection to '%s'", NET_GetAddressString(NET_GetStreamSocketAddress(client->streamsocket)));
    NET_DestroyStreamSocket(client->streamsocket);
    SDL_free(client);  /* any half-received command dies with the connection */
}

int main(int argc, char **argv)
{
    const char *interface = NULL;
    Uint16 server_port = 2382;
    int simulate_failure = 0;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if ((SDL_strcmp(arg, "--port") == 0) && (i < (argc-1))) {
            server_port = (Uint16) SDL_atoi(argv[++i]);
        } else if ((SDL_strcmp(arg, "--simulate-failure") == 0) && (i < (argc-1))) {
            simulate_failure = (int) SDL_atoi(argv[++i]);
        } else {
            interface = arg;
        }
    }

    if (!NET_Init()) {
        SDL_Log("NET_Init failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    if (interface) {
        SDL_Log("Attempting to listen on interface '%s', port %d", interface, (int) server_port);
    } else {
        SDL_Log("Attempting to listen on all interfaces, port %d", (int) server_port);
    }

    simulate_failure = SDL_clamp(simulate_failure, 0, 100);
    if (simulate_failure) {
        SDL_Log("Simulating failure at %d percent", simulate_failure);
    }

    NET_Address *server_addr = NULL;
    if (interface) {
        server_addr = NET_ResolveHostname(interface);
        if (!server_addr || (NET_WaitUntilResolved(server_addr, -1) != NET_SUCCESS)) {
            SDL_Log("Failed to resolve interface for '%s': %s", interface, SDL_GetError());
            if (server_addr) {
                NET_UnrefAddress(server_addr);
            }
            NET_Quit();
            SDL_Quit();
            return 1;
        } else {
            SDL_Log("Interface '%s' resolves to '%s' ...", interface, NET_GetAddressString(server_addr));
        }
    }

    NET_Server *server = NET_CreateServer(server_addr, server_port, 0);
    if (!server) {
        SDL_Log("Failed to create server: %s", SDL_GetError());
    } else {
        SDL_Log("Server is ready! Connect to port %d and send text!", (int) server_port);
        Client *clients[128];
        int num_clients = 0;
        SDL_zeroa(clients);
        void *vsockets[1 + SDL_arraysize(clients)];
        bool done = false;
        while (!done) {
            /* rebuild the wait list each pass: server plus every live client. */
            int num_vsockets = 0;
            vsockets[num_vsockets++] = server;
            for (int i = 0; i < num_clients; i++) {
                vsockets[num_vsockets++] = clients[i]->streamsocket;
            }

            if (NET_WaitUntilInputAvailable(vsockets, num_vsockets, -1) < 0) {
                break;
            }

            NET_StreamSocket *streamsocket = NULL;
            if (!NET_AcceptClient(server, &streamsocket)) {
                SDL_Log("NET_AcceptClient failed: %s", SDL_GetError());
                break;
            } else if (streamsocket) { // new connection!
                SDL_Log("New connection from %s!", NET_GetAddressString(NET_GetStreamSocketAddress(streamsocket)));
                if (num_clients >= (int) SDL_arraysize(clients)) {
                    SDL_Log("  (too many connections, though, so dropping immediately.)");
                    NET_DestroyStreamSocket(streamsocket);
                } else {
                    Client *client = (Client *) SDL_calloc(1, sizeof (Client));
                    if (!client) {
                        NET_DestroyStreamSocket(streamsocket);
                    } else {
                        if (simulate_failure) {
                            NET_SimulateStreamPacketLoss(streamsocket, simulate_failure);
                        }
                        client->streamsocket = streamsocket;
                        client->cmdlen = 0;  /* a new seat always starts with an empty turn */
                        clients[num_clients++] = client;
                    }
                }
            }

            // see if anything has new stuff.
            char buffer[1024];
            for (int i = 0; i < num_clients; i++) {
                bool kill_socket = false;
                Client *client = clients[i];
                const int br = NET_ReadFromStreamSocket(client->streamsocket, buffer, sizeof (buffer));
                if (br < 0) {  // uhoh, socket failed!
                    kill_socket = true;
                } else if (br > 0) {
                    const char *addrstr = NET_GetAddressString(NET_GetStreamSocketAddress(client->streamsocket));
                    SDL_Log("Got %d more bytes from '%s'", br, addrstr);

                    /* Append the new bytes to this connection's partial command,
                       then echo back each command that is now complete. */
                    for (int j = 0; j < br; j++) {
                        const char ch = buffer[j];
                        if (ch == '\n') {  // end of a command!
                            client->cmd[client->cmdlen++] = ch;
                            if (!NET_WriteToStreamSocket(client->streamsocket, client->cmd, client->cmdlen)) {
                                SDL_Log("Failed to echo command back to '%s': %s", addrstr, SDL_GetError());
                                kill_socket = true;
                                break;
                            }
                            client->cmdlen = 0;  /* ready for the next command */
                        } else if (client->cmdlen < (int) (sizeof (client->cmd) - 1)) {
                            client->cmd[client->cmdlen++] = ch;
                        } else {  // command too long, drop the partial and start over.
                            SDL_Log("Command from '%s' is too long, discarding it", addrstr);
                            client->cmdlen = 0;
                        }
                    }
                }

                if (kill_socket) {
                    DestroyClient(client);
                    if (i < (num_clients - 1)) {
                        SDL_memmove(&clients[i], &clients[i+1], sizeof (clients[0]) * ((num_clients - i) - 1));
                    }
                    clients[--num_clients] = NULL;
                    i--;
                }
            }
        }

        SDL_Log("Destroying server...");
        for (int i = 0; i < num_clients; i++) {
            DestroyClient(clients[i]);
        }
        NET_DestroyServer(server);
    }

    SDL_Log("Shutting down...");
    NET_Quit();
    SDL_Quit();
    return 0;
}
