/*
Copyright (c) 2017, The University of Bristol, Senate House, Tyndall Avenue, Bristol, BS8 1TH, United Kingdom.
Copyright (c) 2021, COSIC-KU Leuven, Kasteelpark Arenberg 10, bus 2452, B-3001 Leuven-Heverlee, Belgium.

All rights reserved
*/

#include <iomanip>
#include <iostream>
using namespace std;

#include "Math/Matrix.h"
#include <cstring>
#include "Open_Protocol.h"
#include "Tools/Crypto.h"
#include "config.h"

Open_Protocol::Open_Protocol()
{
  vals.resize(3);
  macs.resize(3);
  sha256.resize(3);
  for (unsigned int i= 0; i < 3; i++)
    {
      macs[i].resize(Share::SD.nmacs);
      SHA256_Init(&sha256[i]);
      // Counts the balance of sends and receives in each connection
      counter[i]= 0;
      // Counts the balance of all opens in each connection
      open_cnt[i]= 0;
    }
}

Open_Protocol::~Open_Protocol()
{
  for (int i= 0; i < 3; i++)
    {
      if (open_cnt[i] > 0)
        {
          cerr << "Problem cleaning up Open_Protocol object. Data is still hanging around" << endl;
          abort();
        }
    }
}

void Open_Protocol::AddToMacs(const vector<Share> &shares, int connection)
{
  for (unsigned int i= 0; i < shares.size(); i++)
    {
      for (unsigned int j= 0; j < Share::SD.nmacs; j++)
        {
          macs[connection][j].push_back(shares[i].mac[j]);
        }
    }
}

void Open_Protocol::AddToValues(const vector<gfp> &values, int connection)
{
  vals[connection].insert(vals[connection].end(), values.begin(), values.end());
}


/* Maximum payload of a single message exchanged during Open_To_All.
 *
 * Previously the whole opening batch was serialized into one message
 * and sent with a blocking write before any party read from the
 * network.  With the send ring used by Open_To_All (each party writes
 * to its peer before reading anything), a single message larger than
 * the transport buffer capacity (about 4.25 MB on default Linux TCP
 * settings, i.e. ~265k field elements) blocks every SSL_write and
 * deadlocks all parties.  Exchanging the batch in bounded chunks,
 * alternating sends and receives, keeps each in-flight message well
 * below the transport capacity and avoids the deadlock.  The byte
 * stream and the protocol semantics are unchanged: chunk boundaries
 * are derived deterministically from S.size() and the chunk size, so
 * all parties agree on the message sequence without extra signaling.
 */
#define OPEN_EXCHANGE_CHUNK_BYTES (1 << 20)

void Open_Protocol::Open_To_All_Begin(vector<gfp> &values,
                                      const vector<Share> &S, Player &P,
                                      int connection,
                                      bool verbose)
{
  values.resize(S.size()); // Get rid of tiresome segfault errors
  /* The actual exchange is performed in Open_To_All_End in bounded
     chunks, alternating sends and receives.  Begin/End are always
     invoked back to back (see Processor), so deferring the network
     traffic to End does not change the observable behaviour. */
  counter[connection]+= S.size();
}

/* All data for the checkig is processed here to ensure
 * we get no inconsistency in check when swapping between
 * connection zero and connection one
 */
void Open_Protocol::Open_To_All_End(vector<gfp> &values, const vector<Share> &S,
                                    Player &P, int connection, bool verbose)
{
  if (verbose)
    {
      cout << "Size: " << S.size() << " " << S[0].a.size() << endl;
    }

  const size_t gs= gfp::size();
  const size_t chunk_vals= OPEN_EXCHANGE_CHUNK_BYTES / gs;
  const uint8_t *P_sbuff= 0;
  unsigned int length, p= P.whoami();
  if (Share::SD.type == Full)
    {
      /* Serialize my shares once; values[] accumulates the running
         sum of all shares as chunks arrive. */
      buff.resize(S.size() * gs);
      length= 0;
      for (unsigned int i= 0; i < S.size(); i++)
        {
          values[i]= S[i].a[0];
          length+= values[i].output(buff.get_buffer() + length);
        }
      bool first= true;
      for (size_t off= 0; off < S.size() || first; off+= chunk_vals)
        {
          first= false;
          size_t c= S.size() - off < chunk_vals ? S.size() - off : chunk_vals;
          gfp a;
          P.send_all(buff.get_buffer() + off * gs, c * gs, connection);
          for (unsigned int j= 0; j < P.nplayers(); j++)
            {
              if (j != p)
                {
                  P_sbuff= P.receive_from_player(j, length, connection);
                  unsigned int l= 0;
                  for (size_t i= 0; i < c; i++)
                    {
                      l+= a.input(P_sbuff + l);
                      values[off + i].add(a);
                    }
                }
            }
        }
      AddToMacs(S, connection);
      AddToValues(values, connection);
    }
  else
    {
      /* Row index of every (player, share) pair in the reconstruction
         matrix, using the same counting order as the original
         implementation. */
      vector<vector<int>> row(P.nplayers());
      int c= 0;
      for (unsigned int j= 0; j < P.nplayers(); j++)
        {
          row[j].assign(Share::SD.M.shares_per_player(j), -1);
          for (unsigned int k= 0; k < Share::SD.M.shares_per_player(j); k++)
            {
              if (j == p)
                {
                  row[j][k]= c++;
                }
              else if (Share::SD.RCt[j][p][k] == 1)
                {
                  row[j][k]= c++;
                }
            }
        }
      size_t nrows= c;

      /* Serialize my contribution for every target player.  The
         layout for target t is: for every k with RCt[p][t][k]==1 (in
         k order), the whole values dimension -- identical to the
         original single-message layout.  myoff[t] is the start byte
         offset of target t's block, nk[t] the number of selected
         shares. */
      vector<uint8_t> mydata;
      vector<size_t> myoff(P.nplayers() + 1, 0);
      vector<unsigned int> nk(P.nplayers(), 0);
      for (unsigned int t= 0; t < P.nplayers(); t++)
        {
          if (Share::SD.OpenC[p][t] == 1 && t != p)
            {
              for (unsigned int k= 0; k < S[0].a.size(); k++)
                {
                  if (Share::SD.RCt[p][t][k] == 1)
                    {
                      nk[t]++;
                      size_t pos= mydata.size();
                      mydata.resize(pos + S.size() * gs);
                      unsigned int l= 0;
                      for (unsigned int i= 0; i < S.size(); i++)
                        {
                          l+= S[i].a[k].output(mydata.data() + pos + l);
                        }
                    }
                }
            }
          myoff[t + 1]= mydata.size();
        }

      /* Exchange in chunks: send my chunk to every target, then read
         one chunk from every sender, then reconstruct and hash the
         chunk.  Every in-flight message is bounded by
         OPEN_EXCHANGE_CHUNK_BYTES (+ header), well below the transport
         buffer capacity, so no party blocks while its peers are also
         writing.  Chunk boundaries are derived deterministically from
         S.size(), so all parties agree on the message sequence. */
      bool first= true;
      for (size_t i0= 0; i0 < S.size() || first; i0+= chunk_vals)
        {
          first= false;
          size_t cvals= S.size() - i0 < chunk_vals ? S.size() - i0 : chunk_vals;

          /* send my chunk to every target player */
          for (unsigned int t= 0; t < P.nplayers(); t++)
            {
              if (Share::SD.OpenC[p][t] == 1 && t != p)
                {
                  size_t nbytes= nk[t] * cvals * gs;
                  vector<uint8_t> chunkbuf(nbytes);
                  size_t w= 0;
                  unsigned int ks= 0;
                  for (unsigned int k= 0; k < S[0].a.size(); k++)
                    {
                      if (Share::SD.RCt[p][t][k] == 1)
                        {
                          memcpy(chunkbuf.data() + w,
                                 mydata.data() + myoff[t] + (ks * S.size() + i0) * gs,
                                 cvals * gs);
                          w+= cvals * gs;
                          ks++;
                        }
                    }
                  P.send_to_player(t, chunkbuf.data(), nbytes, connection);
                }
            }

          vector<vector<gfp>> vs(nrows, vector<gfp>(cvals));
          /* own rows */
          for (unsigned int k= 0; k < Share::SD.M.shares_per_player(p); k++)
            {
              for (size_t i= 0; i < cvals; i++)
                {
                  vs[row[p][k]][i]= S[i0 + i].a[k];
                }
            }
          /* receive one chunk from every sender */
          for (unsigned int j= 0; j < P.nplayers(); j++)
            {
              if (Share::SD.OpenC[j][p] == 1 && j != p)
                {
                  P_sbuff= P.receive_from_player(j, length, connection);
                  unsigned int l= 0;
                  for (unsigned int k= 0; k < Share::SD.M.shares_per_player(j); k++)
                    {
                      if (Share::SD.RCt[j][p][k] == 1)
                        {
                          for (size_t i= 0; i < cvals; i++)
                            {
                              l+= vs[row[j][k]][i].input(P_sbuff + l);
                            }
                        }
                    }
                }
            }

          /* reconstruct and hash this chunk */
          vector<gfp> vchunk(cvals);
          dot_product(vchunk, Share::SD.ReconS[p], vs);
          for (size_t i= 0; i < cvals; i++)
            {
              values[i0 + i]= vchunk[i];
            }
          vector<vector<gfp>> ssv(Share::SD.ReconSS[p].size(), vector<gfp>(cvals));
          Mul(ssv, Share::SD.ReconSS[p], vs);

          vector<uint8_t> hbuf(ssv.size() * cvals * gs);
          length= 0;
          for (size_t i= 0; i < cvals; i++)
            {
              for (size_t j= 0; j < ssv.size(); j++)
                {
                  length+= ssv[j][i].output(hbuf.data() + length);
                }
            }
          SHA256_Update(&sha256[connection], hbuf.data(), length);
        }
    }
  counter[connection]-= S.size();
  open_cnt[connection]+= values.size();
  if (open_cnt[connection] > open_check_gap && counter[connection] == 0)
    {
      RunOpenCheck(P, "", connection);
    }
}


/* We run it on the connection c as other connection might have
 * some opening still to do
 */
void Open_Protocol::RunOpenCheck(Player &P, const string &aux, int connection, bool verbose)
{
  if (Share::SD.type == Full)
    {
      uint8_t seed[SEED_SIZE];
      Create_Random_Seed(seed, SEED_SIZE, P, connection);
      PRNG G;
      G.SetSeedFromRandom(seed);

      int neqs= Share::SD.nmacs;
      vector<vector<gfp>> tau(neqs, vector<gfp>(P.nplayers()));

      vector<gfp> gami(neqs), a(neqs);

      gfp r, temp;
      for (int j= 0; j < neqs; j++)
        {
          a[j].assign_zero();
          gami[j].assign_zero();
          for (int i= 0; i < open_cnt[connection]; i++)
            {
              r.randomize(G);
              temp.mul(r, vals[connection][i]);
              a[j].add(temp);

              temp.mul(r, macs[connection][j][i]);
              gami[j].add(temp);
            }
          macs[connection][j].erase(macs[connection][j].begin(), macs[connection][j].begin() + open_cnt[connection]);
          temp.mul(a[j], P.get_mac_key(j));
          tau[j][P.whoami()].sub(gami[j], temp);
        }
      vals[connection].erase(vals[connection].begin(), vals[connection].begin() + open_cnt[connection]);

      Commit_And_Open(tau, P, false, connection);

      gfp t;
      for (int j= 0; j < neqs; j++)
        {
          t.assign_zero();
          for (unsigned int i= 0; i < P.nplayers(); i++)
            {
              t.add(tau[j][i]);
            }
          if (!t.is_zero())
            {
              throw mac_fail();
            }
        }

      // Now check everyone is OK, in case I am honest and another honest
      // player aborted
      //   - Removes need for the Broadcast check in original SPDZ
      vector<string> OK(P.nplayers());
      OK[P.whoami()]= "Y";
      P.Broadcast_Receive(OK, false, connection);
      for (unsigned int i= 0; i < P.nplayers(); i++)
        {
          if (OK[i].compare("Y") != 0)
            {
              throw mac_fail();
            }
        }
    }
  else
    {
      unsigned char hash[SHA256_DIGEST_LENGTH];
      SHA256_Final(hash, &sha256[connection]);
      string ss((char *) hash, SHA256_DIGEST_LENGTH);
      if (verbose)
        {
          printf("Open Check: Sending  : %d : ", P.whoami());
          for (unsigned int i= 0; i < SHA256_DIGEST_LENGTH; i++)
            {
              printf("%02x", (uint8_t) ss.c_str()[i]);
            }
          printf("\n");
          printf("%lu %d\n", ss.size(), SHA256_DIGEST_LENGTH);
        }
      P.send_all(ss, connection, verbose);
      for (unsigned int i= 0; i < P.nplayers(); i++)
        {
          if (i != P.whoami())
            {
              string is;
              P.receive_from_player(i, is, connection, verbose);
              if (verbose)
                {
                  printf("Open Check: Received : %d : ", i);
                  for (unsigned int i= 0; i < SHA256_DIGEST_LENGTH; i++)
                    {
                      printf("%02x", (uint8_t) is.c_str()[i]);
                    }
                  printf("\n");
                  printf("%lu %d\n", is.size(), SHA256_DIGEST_LENGTH);
                }
              if (is != ss)
                {
                  throw hash_fail();
                }
            }
        }
      SHA256_Init(&sha256[connection]);
    }

  // Now deal with the auxillary string
  if (aux.size() != 0)
    {
      if (verbose)
        {
          printf("Auxillary Check: Sending  : %d : ", P.whoami());
          for (unsigned int i= 0; i < aux.size(); i++)
            {
              printf("%02x", (uint8_t) aux.c_str()[i]);
            }
          printf("\n");
        }
      P.send_all(aux, connection, verbose);
      for (unsigned int i= 0; i < P.nplayers(); i++)
        {
          if (i != P.whoami())
            {
              string is;
              P.receive_from_player(i, is, connection, verbose);
              if (verbose)
                {
                  printf("Auxillary Check: Received : %d : ", i);
                  for (unsigned int i= 0; i < is.size(); i++)
                    {
                      printf("%02x", (uint8_t) is.c_str()[i]);
                    }
                  printf("\n");
                }
              if (is != aux)
                {
                  throw inconsistent_inputs();
                }
            }
        }
    }
  open_cnt[connection]= 0;
}

void Open_Protocol::Open_To_One_Begin(unsigned int player_num,
                                      const vector<Share> &S, Player &P)
{
  if (player_num == P.whoami())
    {
      throw sending_error();
    }

  unsigned long max_len= S.size() * gfp::size() * Share::SD.M.row_dim();

  buff.resize(max_len);

  unsigned int length= 0;
  for (unsigned int k= 0; k < Share::SD.M.shares_per_player(P.whoami()); k++)
    {
      for (unsigned int i= 0; i < S.size(); i++)
        {
          length+= S[i].a[k].output(buff.get_buffer() + length);
        }
    }
  P.send_to_player(player_num, buff.get_buffer(), length, 0);
}

void Open_Protocol::Open_To_One_End(vector<gfp> &values, const vector<Share> &S,
                                    Player &P)
{
  const uint8_t *P_sbuff= 0;
  unsigned int length, p= P.whoami();
  if (Share::SD.type == Full)
    {
      // Assign own shares
      for (unsigned int i= 0; i < S.size(); i++)
        {
          values[i]= S[i].a[0];
        }
      // Do the rest
      gfp temp;
      for (unsigned int j= 0; j < P.nplayers(); j++)
        {
          if (j != p)
            {
              P_sbuff= P.receive_from_player(j, length, 0);
              length= 0;
              for (unsigned int i= 0; i < S.size(); i++)
                {
                  length+= temp.input(P_sbuff + length);
                  values[i].add(temp);
                }
            }
        }
    }
  else
    {
      vector<vector<gfp>> vs(Share::SD.Parity[0].size(), vector<gfp>(S.size()));
      int c= 0;
      for (unsigned int j= 0; j < P.nplayers(); j++)
        {
          if (j != p)
            {
              P_sbuff= P.receive_from_player(j, length, 0);
            }
          length= 0;
          for (unsigned int k= 0; k < Share::SD.M.shares_per_player(j); k++)
            {
              if (j == p)
                {
                  for (unsigned int i= 0; i < S.size(); i++)
                    {
                      vs[c][i]= S[i].a[k];
                    }
                }
              else
                {
                  for (unsigned int i= 0; i < S.size(); i++)
                    {
                      length+= vs[c][i].input(P_sbuff + length);
                    }
                }
              c++;
            }
        }
      // We now have the matrix of shares. So check parity and reconstruct the secret
      vector<vector<gfp>> check(Share::SD.Parity.size(), vector<gfp>(vs[0].size()));
      Mul(check, Share::SD.Parity, vs);
      for (unsigned int i= 0; i < S.size(); i++)
        {
          for (unsigned int j= Share::SD.M.col_dim(); j < check.size(); j++)
            {
              if (!check[j][i].is_zero())
                {
                  throw receiving_error();
                }
            }
          values[i].assign_zero();
          for (unsigned int j= 0; j < Share::SD.M.col_dim(); j++)
            {
              values[i].add(check[j][i]);
            }
        }
    }
}
