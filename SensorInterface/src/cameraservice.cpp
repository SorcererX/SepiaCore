#include <cameraservice.h>
#include <exception>
#include <sepia/comm2/dispatcher.h>

CameraService::CameraService( const std::string& a_interface, std::vector< FeatureCamera* > a_cameras )
    : m_interface( a_interface )
    , m_cameras( std::move( a_cameras ) )
{
    // Changes the cameras report by themselves go to every client, as a complete list nobody asked for.
    for( std::size_t i = 0; i < m_cameras.size(); i++ )
    {
        FeatureCamera* camera = m_cameras[ i ];
        camera->setChanged( [ this, camera, key = m_interface + ":" + std::to_string( i ) ]
        { sendFeatures( camera, key, 0, "" ); } );
    }
}

CameraService::~CameraService()
{
    // The capture's threads run on after the service.
    for( FeatureCamera* camera : m_cameras )
    {
        camera->setChanged( nullptr );
    }
}

FeatureCamera* CameraService::find( const std::string& a_camera ) const
{
    const std::string prefix = m_interface + ":";
    if( a_camera.compare( 0, prefix.size(), prefix ) != 0 )
    {
        return nullptr;
    }

    for( std::size_t i = 0; i < m_cameras.size(); i++ )
    {
        if( a_camera == prefix + std::to_string( i ) )
        {
            return m_cameras[ i ];
        }
    }

    return nullptr;
}

void CameraService::receive( const camera_msgs::RequestCameraList& a_msg )
{
    camera_msgs::CameraList msg;
    msg.set_request_id( a_msg.request_id() );
    msg.set_interface( m_interface );
    for( std::size_t i = 0; i < m_cameras.size(); i++ )
    {
        camera_msgs::CameraEntry* entry = msg.add_cameras();
        *entry = m_cameras[ i ]->entry();
        entry->set_camera( m_interface + ":" + std::to_string( i ) );
        entry->set_interface( m_interface );
    }

    sepia::comm2::Dispatcher< camera_msgs::CameraList >::send( &msg );
}

void CameraService::sendFeatures( FeatureCamera* a_camera, const std::string& a_key, uint32_t a_requestId, const std::string& a_error )
{
    camera_msgs::Features msg;
    msg.set_request_id( a_requestId );
    msg.set_camera( a_key );
    msg.set_complete( true );
    msg.set_error( a_error );
    a_camera->features( msg, false );
    sepia::comm2::Dispatcher< camera_msgs::Features >::send( &msg );
}

void CameraService::receive( const camera_msgs::RequestFeatures& a_msg )
{
    FeatureCamera* camera = find( a_msg.camera() );
    if( !camera )
    {
        // Another SensorInterface's camera, if it has our prefix nobody else answers.
        if( a_msg.camera().rfind( m_interface + ":", 0 ) == 0 )
        {
            camera_msgs::Features msg;
            msg.set_request_id( a_msg.request_id() );
            msg.set_camera( a_msg.camera() );
            msg.set_error( "no such camera" );
            sepia::comm2::Dispatcher< camera_msgs::Features >::send( &msg );
        }

        return;
    }

    camera_msgs::Features msg;
    msg.set_request_id( a_msg.request_id() );
    msg.set_camera( a_msg.camera() );
    msg.set_complete( !a_msg.volatile_only() );
    camera->features( msg, a_msg.volatile_only() );
    sepia::comm2::Dispatcher< camera_msgs::Features >::send( &msg );
}

void CameraService::receive( const camera_msgs::SetFeature& a_msg )
{
    FeatureCamera* camera = find( a_msg.camera() );
    if( !camera )
    {
        return;
    }

    // The answer is sent when the change is done, possibly from the camera's thread.
    try
    {
        camera->set( a_msg, [ this, camera, key = a_msg.camera(), requestId = a_msg.request_id() ]( const std::string& a_error )
        { sendFeatures( camera, key, requestId, a_error ); } );
    }
    catch( const std::exception& a_error )
    {
        sendFeatures( camera, a_msg.camera(), a_msg.request_id(), a_error.what() );
    }
}

void CameraService::receive( const camera_msgs::SetFeatures& a_msg )
{
    FeatureCamera* camera = find( a_msg.camera() );
    if( !camera )
    {
        return;
    }

    // One answer, when all are set.
    try
    {
        camera->setAll( a_msg, [ this, camera, key = a_msg.camera(), requestId = a_msg.request_id() ]( const std::string& a_error )
        { sendFeatures( camera, key, requestId, a_error ); } );
    }
    catch( const std::exception& a_error )
    {
        sendFeatures( camera, a_msg.camera(), a_msg.request_id(), a_error.what() );
    }
}
