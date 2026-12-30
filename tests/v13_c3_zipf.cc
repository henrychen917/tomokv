// Independent capacity check from the event log. With constant Zipf demand,
// even a debt-free target cannot absorb more than its spare per turn. Its
// actual headroom can only be smaller once control and queued work count.
#include <algorithm>
#include <cassert>
#include <cmath>
#include <iostream>
#include <random>
#include <sstream>
#include <vector>

int main() {
    unsigned last_n=0, last_seed=0, moves=0, over=0;
    unsigned expected=0, relief=0;
    if (!(std::cin>>expected>>relief) || !expected || relief>expected) return 2;
    std::vector<unsigned> origin, owner;
    std::string line;
    constexpr long tick=1'000'000;
    while (std::getline(std::cin,line)) {
        std::istringstream in(line);
        std::string shape, arm, outcome;
        unsigned n,k,seed,load,from,to,sid;
        unsigned long at,gain,price,penalty,idle,cost;
        double err;
        if (!(in>>shape) || shape!="zipf") continue;
        if (!(in>>n>>k>>seed>>load>>arm>>at>>from>>to>>sid>>gain>>price>>penalty
                >>err>>idle>>outcome>>cost)) return 2;
        if (arm!="live" || outcome!="move") continue;
        if (last_n!=n || last_seed!=seed) {
            origin.resize(n*std::min(k,256/n));
            for (unsigned j=0;j<origin.size();++j) origin[j]=j%n;
            std::mt19937 rng(seed);
            std::shuffle(origin.begin(),origin.end(),rng);
            owner=origin;
            last_n=n;
            last_seed=seed;
        }
        assert(owner.at(sid)==from && gain>price);
        auto work=[&](unsigned j) {
            return std::lround(tick*std::pow(j+1.,-1.2)*(4+(to&1))/(4+(origin[j]&1)));
        };
        long free=tick/2;
        for (unsigned j=0;j<owner.size();++j)
            if (owner[j]==to) free-=work(j);
        if (free<=work(sid)) {
            ++over;
            std::cout<<"n="<<n<<" seed="<<seed<<" at_ns="<<at<<" sid="<<sid
                     <<" from="<<from<<" to="<<to<<" k_error="<<err
                     <<" spare_ns="<<free<<" need_ns="<<work(sid)<<'\n';
        }
        ++moves;
        owner[sid]=to;
    }
    assert(moves==expected && moves-over==relief);
    std::cout<<"zipf adoptions="<<moves<<" over_capacity="<<over<<'\n';
}
