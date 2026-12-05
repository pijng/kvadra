package relay

import (
	"sync/atomic"

	"github.com/pion/interceptor"
	"github.com/pion/rtp"
)

// rtpOutCounter counts RTP packets our senders hand to the DTLS/SRTP
// transport. pion v4's PeerConnection.GetStats only emits inbound-rtp stats
// for receivers; it never emits outbound-rtp for senders, so a counter read
// from GetStats is structurally always zero. This interceptor is the
// independent proof that WriteSample really put RTP on the wire.
type rtpOutCounter struct {
	packets atomic.Int64
	bytes   atomic.Int64
	errors  atomic.Int64
}

// factory returns an interceptor.Factory that plugs this counter into the
// RTP writer chain of every local stream.
func (c *rtpOutCounter) factory() interceptor.Factory { return &rtpOutFactory{c: c} }

type rtpOutFactory struct{ c *rtpOutCounter }

func (f *rtpOutFactory) NewInterceptor(string) (interceptor.Interceptor, error) {
	return &rtpOutInterceptor{c: f.c}, nil
}

// rtpOutInterceptor sits last in the chain, next to the SRTP writer, so it
// counts only packets that were successfully written to the transport.
type rtpOutInterceptor struct {
	interceptor.NoOp
	c *rtpOutCounter
}

func (i *rtpOutInterceptor) BindLocalStream(_ *interceptor.StreamInfo, writer interceptor.RTPWriter) interceptor.RTPWriter {
	return interceptor.RTPWriterFunc(func(h *rtp.Header, payload []byte, a interceptor.Attributes) (int, error) {
		n, err := writer.Write(h, payload, a)
		if err != nil {
			i.c.errors.Add(1)
			return n, err
		}
		i.c.packets.Add(1)
		i.c.bytes.Add(int64(len(payload)))
		return n, nil
	})
}
