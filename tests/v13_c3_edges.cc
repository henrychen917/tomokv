// Independent check of the first qualification for a transfer.
// Read Python's exact MT states. First-qualification control only. Connections
// are never moved by C3. The repeated shard transfers are in v13_c3_sim.cc.
#include <algorithm>
#include <cassert>
#include <cmath>
#include <iostream>
#include <random>

struct First { int us = 0, count = 0; };
First edges(int load, int clients, std::mt19937 rng) {
    auto draw = [&] {
        unsigned a = rng()>>5, b = rng()>>6;
        return (a*67108864.0+b)/9007199254740992.0;
    };
    int run[2]{}, idle[2]{}, opened[2]{-1,-1}, base[2]{};
    constexpr int dt = 10, cost = 20; // original comparator, microseconds
    for (int tick=0; tick<20000000/dt; ++tick) {
        for (unsigned i : {0,1}) {
            bool active = load == -1 ? tick%4!=0 : load == -2 ? !i || tick%4==0 :
                          draw() < load/100.;
            if (active) run[i] += dt;
            else { run[i]=0; idle[i]+=dt; }
        }
        for (unsigned b : {0,1}) {
            if (run[1-b]<cost || run[b]>=cost) opened[b]=-1;
            else if (!run[b]) {
                if (opened[b]<0) { opened[b]=tick; base[b]=idle[b]; continue; }
                int spare = idle[b]-base[b];
                double per = (tick-opened[b])*dt/(2.*clients);
                int count = std::min(clients,int(spare/(per+cost)));
                if (count && per>=cost)
                    return {tick*dt,std::min(count,std::max(1,int(std::nearbyint(spare/(2*per)))))};
            }
        }
    }
    return {};
}

int main() {
    constexpr int expected[3][3] = {{4969470,7058050,3662950},{62490,31170,20680},
                                    {2144020,859860,791980}};
    std::cout<<"seed load clients first_us bundle\n";
    for (int seed : {1,2,3}) {
        std::mt19937 rng;
        if (!(std::cin>>rng)) return 2;
        for (int load : {30,60,90,-1,-2}) {
            for (int n : {2,4,8,16}) {
                const auto [us,k] = edges(load,n,rng);
                if (n==2 && load>0) assert(us==expected[load/30-1][seed-1]);
                if (n==16) assert(load==-2 ? us==650 && k==12 : !us);
                std::cout<<seed<<' '<<load<<' '<<n<<' '<<us<<' '<<k<<'\n';
            }
        }
    }
}
