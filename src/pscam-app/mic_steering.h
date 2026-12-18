#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdint>

// Optional steering for 808-row mode. Estimate interchannel delay on
// windowed speech-band data far from the recurring frame splice. No
// allocation, locking or extra buffering on the parser's critical path.
struct MicSteering {
    using C = std::complex<double>;
    using Delays = std::array<double,4>;
    static constexpr int N=512, lo=10, hi=78; // 947..7386 Hz at 48480
    using Spectrum = std::array<C,N>;
    Delays target{0,.81,3.94,5.76}, previous{};
    std::array<std::array<C,hi+1>,3> cross{};
    int frames=0, active=0, updates=0;
    bool pending=false;

    static void fft(Spectrum& x) {
        static const auto roots=[]{
            std::array<C,N/2> r{};
            for(int i=0;i<N/2;++i) r[i]=std::polar(1.,-6.283185307179586*i/N);
            return r;
        }();
        for(int i=1,j=0;i<N;++i){
            int bit=N/2;
            for(;j&bit;bit>>=1) j^=bit;
            j^=bit;
            if(i<j) std::swap(x[i],x[j]);
        }
        for(int m=1;m<N;m*=2)
            for(int i=0;i<N;i+=2*m)
                for(int j=0;j<m;++j){
                    C v=x[i+j+m]*roots[j*(N/2/m)];
                    x[i+j+m]=x[i+j]-v;
                    x[i+j]+=v;
                }
    }

    void observe(const int16_t* four) {
        // Every other frame, 0.5 s non-overlapping estimates. Reject
        // quiet or narrowband data before allowing any change of aim.
        if (++frames%2) return;
        const int16_t* x=four+4*148;
        double energy=0;
        for(int i=1;i<N;++i){
            const double d=x[4*i]-x[4*i-4];
            energy+=d*d;
        }
        if(energy>N*24.*24.){
            static const auto window=[]{
                std::array<double,N> w{};
                for(int i=0;i<N;++i) w[i]=.5-.5*std::cos(6.283185307179586*i/(N-1));
                return w;
            }();
            Spectrum ref{}, channel{};
            for(int i=0;i<N;++i) ref[i]=window[i]*x[4*i];
            fft(ref);
            double peak=0;
            for(int j=lo;j<=hi;++j) peak=std::max(peak,std::norm(ref[j]));
            int occupied=0;
            for(int j=lo;j<=hi;++j) occupied+=std::norm(ref[j])>peak*.001;
            if(occupied>=12){
                for(int c=1;c<4;++c){
                    for(int i=0;i<N;++i) channel[i]=window[i]*x[4*i+c];
                    fft(channel);
                    for(int j=lo;j<=hi;++j) cross[c-1][j]+=ref[j]*std::conj(channel[j]);
                }
                ++active;
            }
        }
        if(frames<30) return;
        if(active>=5) estimate();
        else pending=false;
        cross={}; frames=active=0;
    }

    void estimate() {
        Delays candidate{};
        for(int c=1;c<4;++c){
            Spectrum corr{};
            for(int j=lo;j<=hi;++j){
                const C v=cross[c-1][j];
                corr[j]=std::conj(v)/std::max(1.,std::abs(v));
            }
            fft(corr);
            auto value=[&](int k){return corr[(k+N)%N].real()/(hi-lo+1);};
            int best=0;
            for(int k=-16;k<=16;++k) if(value(k)>value(best)) best=k;
            if(std::abs(best)>9 || value(best)<.36){pending=false; return;}
            const double a=value(best-1),b=value(best),d=value(best+1);
            candidate[c]=best+.5*(d-a)/std::max(1e-9,2*b-a-d);
        }
        // A common delay makes either arrival direction causal. Bound
        // the span so the default bridge still covers all shifted splices.
        const double earliest=*std::min_element(candidate.begin(),candidate.end());
        for(double& v:candidate) v-=earliest;
        if(*std::max_element(candidate.begin(),candidate.end())>9){pending=false; return;}
        bool stable=pending;
        double change=0;
        for(int c=0;c<4;++c){
            if(std::abs(candidate[c]-previous[c])>.85) stable=false;
            change=std::max(change,std::abs(candidate[c]-target[c]));
        }
        if(stable && change>.6){
            for(int c=0;c<4;++c) target[c]=.5*(candidate[c]+previous[c]);
            ++updates;
        }
        previous=candidate;
        pending=true;
    }
};
