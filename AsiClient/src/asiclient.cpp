#include "asiclient.h"
#include <sepia/comm2/global.h>
#include <sepia/comm2/receiver.h>
#include <sepia/comm2/scopedmessagesender.h>
#include <cerrno>
#include <cstring>
#include <random>

namespace
{
    // Waiting for SensorInterface's camera list: tries until it answers, as a new connection can lose the first
    // messages; once it has answered, one try.
    constexpr int sm_connectTries = 8;
    constexpr int sm_connectTryMs = 150;
    constexpr int sm_refreshMs = 500;
    // A camera's features: SensorInterface reads all of ZWO's controls for them.
    constexpr int sm_featuresMs = 2000;
}

AsiClient& AsiClient::instance()
{
    // Never destroyed: at exit the program's threads may still use it, and its thread may already be gone.
    static AsiClient* client = new AsiClient();
    return *client;
}

AsiClient::AsiClient()
    : m_global( sepia::comm2::Global::instance() )
{
    std::random_device random;
    m_nextRequestId = random();
    // Bound and connected before the thread starts, so no wake is lost.
    const std::string wakeAddress = "inproc://asiclient-wake";
    m_wakeReceiver = std::make_unique< zmq::socket_t >( m_global->getContext(), zmq::socket_type::pull );
    m_wakeReceiver->set( zmq::sockopt::linger, 0 );
    m_wakeReceiver->bind( wakeAddress );
    m_wakeSender = std::make_unique< zmq::socket_t >( m_global->getContext(), zmq::socket_type::push );
    m_wakeSender->set( zmq::sockopt::linger, 0 );
    m_wakeSender->connect( wakeAddress );
    m_thread = std::thread( &AsiClient::commThread, this );
    m_thread.detach();
}

std::mutex& AsiClient::mutex()
{
    return m_mutex;
}

uint32_t AsiClient::nextRequestId()
{
    // 0 means "not an answer" in camera_msgs.
    if( ++m_nextRequestId == 0 )
    {
        ++m_nextRequestId;
    }

    return m_nextRequestId;
}

void AsiClient::wake()
{
    // ZeroMQ's sockets may be used from several threads one at a time.
    std::lock_guard< std::mutex > lock( m_sendMutex );
    if( !m_wakeSender->send( zmq::message_t(), zmq::send_flags::dontwait ) )
    {
        // The thread has many wakes waiting already.
    }
}

void AsiClient::commThread()
{
    sepia::comm2::ScopedMessageSender sender;
    // Non-blocking: exec() is only called when a message is there, and poll() waits for messages and sends together.
    sepia::comm2::Receiver receiver( this, 0 );
    const int socketFd = receiver.getSocketFileDescriptor();
    while( true )
    {
        std::deque< std::function< void() > > outgoing;
        {
            std::lock_guard< std::mutex > lock( m_sendMutex );
            outgoing.swap( m_outgoing );
        }

        for( auto& send : outgoing )
        {
            send();
        }

        // ZeroMQ's descriptor only signals changes: read every message before waiting on it again.
        while( receiver.getHaveMessagesAvailable() )
        {
            receiver.exec();
        }

        // zmq_poll() waits on ZeroMQ's sockets and on the Receiver's descriptor (a socket on Windows) together.
        zmq::pollitem_t items[ 2 ] = { { m_wakeReceiver->handle(), 0, ZMQ_POLLIN, 0 },
                                       { nullptr, static_cast< zmq::fd_t >( socketFd ), ZMQ_POLLIN, 0 } };
        try
        {
            if( zmq::poll( items, socketFd != -1 ? 2 : 1, std::chrono::milliseconds( 100 ) ) > 0 && ( items[ 0 ].revents & ZMQ_POLLIN ) )
            {
                zmq::message_t wakeMessage;
                while( m_wakeReceiver->recv( wakeMessage, zmq::recv_flags::dontwait ) )
                {
                }
            }
        }
        catch( const zmq::error_t& )
        {
            // Interrupted: the loop checks again.
        }
    }
}

void AsiClient::storeReply( uint32_t a_requestId, const google::protobuf::Message& a_msg )
{
    if( a_requestId != 0 && m_waiting.count( a_requestId ) && !m_replies.count( a_requestId ) )
    {
        m_replies[ a_requestId ].reset( a_msg.New() );
        m_replies[ a_requestId ]->CopyFrom( a_msg );
        m_replied.notify_all();
    }
}

int AsiClient::refreshCameras()
{
    bool connected = false;
    {
        std::lock_guard< std::mutex > lock( m_mutex );
        connected = m_connected;
    }

    // Every SensorInterface answers; receive() keeps only the ASI one's answer.
    camera_msgs::RequestCameraList request;
    camera_msgs::CameraList reply;
    bool answered = false;
    for( int i = 0; i < ( connected ? 1 : sm_connectTries ) && !answered; i++ )
    {
        answered = this->request( request, reply, connected ? sm_refreshMs : sm_connectTryMs );
    }

    std::vector< Camera* > listed;
    {
        std::lock_guard< std::mutex > lock( m_mutex );
        m_connected = answered;
        m_refreshed = true;
        m_order.clear();
        if( !answered )
        {
            return 0;
        }

        for( const auto& entry : reply.cameras() )
        {
            const std::size_t colon = entry.camera().find( ':' );
            if( colon == std::string::npos )
            {
                continue;
            }

            const int id = std::atoi( entry.camera().c_str() + colon + 1 );
            auto& camera = m_cameras[ id ];
            if( !camera )
            {
                camera = std::make_unique< Camera >();
                camera->m_id = id;
                camera->m_key = entry.camera();
            }

            camera->m_entry = entry;
            listed.push_back( camera.get() );
        }
    }

    // All features of each camera: its information for ASIGetCameraProperty. A camera that does not answer is left out.
    std::vector< int > order;
    for( Camera* camera : listed )
    {
        camera_msgs::RequestFeatures features;
        features.set_camera( camera->m_key );
        camera_msgs::Features answer;
        if( this->request( features, answer, sm_featuresMs ) && answer.error().empty() )
        {
            order.push_back( camera->m_id );
        }
    }

    std::lock_guard< std::mutex > lock( m_mutex );
    m_order = order;
    if( !m_order.empty() )
    {
        const auto& features = m_cameras[ m_order.front() ]->m_features;
        auto version = features.find( "SDKVersion" );
        if( version != features.end() && !version->second.string_value().empty() )
        {
            std::strncpy( m_sdkVersion, version->second.string_value().c_str(), sizeof( m_sdkVersion ) - 1 );
        }
    }

    return static_cast< int >( m_order.size() );
}

AsiClient::Camera* AsiClient::findKey( const std::string& a_key )
{
    for( const auto& camera : m_cameras )
    {
        if( camera.second->m_key == a_key )
        {
            return camera.second.get();
        }
    }

    return nullptr;
}

AsiClient::Camera* AsiClient::findCamera( int a_cameraId )
{
    auto it = m_cameras.find( a_cameraId );
    return it == m_cameras.end() ? nullptr : it->second.get();
}

AsiClient::Camera* AsiClient::cameraAt( int a_index )
{
    if( a_index < 0 || a_index >= static_cast< int >( m_order.size() ) )
    {
        return nullptr;
    }

    return findCamera( m_order[ a_index ] );
}

int AsiClient::cameraCount()
{
    return static_cast< int >( m_order.size() );
}

bool AsiClient::hasRefreshed()
{
    return m_refreshed;
}

const char* AsiClient::sdkVersion()
{
    return m_sdkVersion;
}

// The reports below come for every client of SensorInterface: each keeps the cached state up to date.
void AsiClient::receive( const camera_msgs::CameraList& a_msg )
{
    std::lock_guard< std::mutex > lock( m_mutex );
    // Other SensorInterfaces (ARAVIS, ...) answer too: their cameras do not have ZWO's API.
    if( a_msg.interface() == "ASI" )
    {
        storeReply( a_msg.request_id(), a_msg );
    }
}

void AsiClient::receive( const camera_msgs::Features& a_msg )
{
    std::lock_guard< std::mutex > lock( m_mutex );
    Camera* camera = findKey( a_msg.camera() );
    if( camera && a_msg.features_size() > 0 )
    {
        if( a_msg.complete() )
        {
            camera->m_features.clear();
            camera->m_controls.clear();
        }

        for( const camera_msgs::Feature& feature : a_msg.features() )
        {
            auto inserted = camera->m_features.insert_or_assign( feature.name(), feature );
            if( inserted.second && feature.has_native_id() )
            {
                camera->m_controls.push_back( feature.name() );
            }
        }

        camera->m_featuresTime = Clock::now();
    }

    storeReply( a_msg.request_id(), a_msg );
}
