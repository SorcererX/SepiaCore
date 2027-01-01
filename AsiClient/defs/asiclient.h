#ifndef ASICLIENT_H
#define ASICLIENT_H
#include "camera_msgs.pb.h"
#include <sepia/comm2/dispatcher.h>
#include <sepia/comm2/observer.h>
#include <sepia/reader.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include <zmq.hpp>

namespace sepia::comm2
{
    class Global;
}

// The client side of SensorInterface's ZWO cameras (--interface ASI), behind the ASI* functions of asicamera2.cpp:
// settings go over SepiaComm as camera_msgs.proto's generic features, frames come from each camera's SepiaStream.
// SensorInterface's ASI cameras carry all of ZWO's API in their features: ZWO's controls have their control type
// (native_id) and default, and "Device information" holds what ASI_CAMERA_INFO needs.
//
// One thread owns the SepiaComm sockets: it sends what the API calls queue and receives the reports, so the
// program may call from any thread. A program's thread waits on m_replied for the report answering its request.
class AsiClient final : public sepia::comm2::Observer< camera_msgs::CameraList >,
                        public sepia::comm2::Observer< camera_msgs::Features >
{
public:
    using Clock = std::chrono::steady_clock;

    struct Camera
    {
        // Set once, when the camera is first listed.
        // Its ZWO camera ID: the number in its key ("ASI:<id>").
        int m_id = 0;
        std::string m_key;

        // Guarded by AsiClient::mutex().
        camera_msgs::CameraEntry m_entry;
        // The features by name, and the names of ZWO's controls (those with a native_id) in SensorInterface's order.
        std::map< std::string, camera_msgs::Feature > m_features;
        std::vector< std::string > m_controls;
        Clock::time_point m_featuresTime;
        Clock::time_point m_featuresRequested;
        bool m_open = false;
        // What this program started, to stop it when it closes the camera.
        bool m_startedVideo = false;
        bool m_startedExposure = false;
        // The exposure frame was read with ASIGetDataAfterExp: the exposure status is idle again.
        bool m_exposureDownloaded = false;

        // The stream. Reads can wait long, so they hold m_readerMutex and not AsiClient::mutex().
        std::mutex m_readerMutex;
        std::unique_ptr< sepia::Reader > m_reader;
        std::atomic< uint32_t > m_lastVideoFrame{ 0 };
    };

    static AsiClient& instance();

    std::mutex& mutex();
    // Asks SensorInterface for its cameras; the count, 0 if it does not answer.
    int refreshCameras();
    // Called with mutex() held. Camera objects live as long as the program, so the pointers stay valid.
    Camera* findCamera( int a_cameraId );
    Camera* cameraAt( int a_index );
    int cameraCount();
    bool hasRefreshed();
    const char* sdkVersion();

    // Sends a_msg and waits up to a_timeoutMs for the report that answers it. Called without mutex() held.
    template< typename Reply, typename Request >
    bool request( Request& a_msg, Reply& a_reply, int a_timeoutMs )
    {
        std::unique_lock< std::mutex > lock( m_mutex );
        const uint32_t id = nextRequestId();
        a_msg.set_request_id( id );
        m_waiting.insert( id );
        queueSend( a_msg );
        const bool answered = m_replied.wait_for( lock, std::chrono::milliseconds( a_timeoutMs ), [ & ]
        { return m_replies.count( id ) > 0; } );
        m_waiting.erase( id );
        if( !answered )
        {
            return false;
        }

        auto* reply = dynamic_cast< Reply* >( m_replies[ id ].get() );
        if( reply )
        {
            a_reply = *reply;
        }

        m_replies.erase( id );
        return reply != nullptr;
    }

    // Sends a_msg without waiting for an answer (request_id 0). Called with or without mutex() held.
    template< typename Request >
    void post( const Request& a_msg )
    {
        queueSend( a_msg );
    }

protected:
    void receive( const camera_msgs::CameraList& a_msg ) override;
    void receive( const camera_msgs::Features& a_msg ) override;

private:
    AsiClient();
    void commThread();
    uint32_t nextRequestId();
    Camera* findKey( const std::string& a_key );
    void storeReply( uint32_t a_requestId, const google::protobuf::Message& a_msg );

    template< typename Request >
    void queueSend( const Request& a_msg )
    {
        {
            std::lock_guard< std::mutex > lock( m_sendMutex );
            m_outgoing.push_back( [ msg = a_msg ]
            { sepia::comm2::Dispatcher< Request >::send( &msg ); } );
        }

        wake();
    }

    void wake();

    // Kept so the ZeroMQ context outlives the sockets: destroying it at exit would wait for them forever.
    std::shared_ptr< sepia::comm2::Global > m_global;
    std::mutex m_mutex;
    std::condition_variable m_replied;
    std::set< uint32_t > m_waiting;
    std::map< uint32_t, std::unique_ptr< google::protobuf::Message > > m_replies;
    uint32_t m_nextRequestId = 0;
    std::map< int, std::unique_ptr< Camera > > m_cameras;
    std::vector< int > m_order;
    bool m_refreshed = false;
    bool m_connected = false;
    char m_sdkVersion[ 64 ] = "1, 42, 0, 0";

    std::mutex m_sendMutex;
    std::deque< std::function< void() > > m_outgoing;
    // Wakes the thread when there is something to send: an empty message from m_wakeSender (used under m_sendMutex)
    // to the thread's m_wakeReceiver, which it polls together with the Receiver.
    std::unique_ptr< zmq::socket_t > m_wakeSender;
    std::unique_ptr< zmq::socket_t > m_wakeReceiver;
    std::thread m_thread;
};

#endif // ASICLIENT_H
